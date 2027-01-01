#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/cpu_affinity.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"
#include "petit/radiant_screenshot.hpp"
#include "petit/tasks.hpp"
#include "tasks/task_internal.hpp"
#include "test_framework.hpp"

namespace {

using namespace petit;
using namespace petit::common;

void set_test_env(const char* name, const char* value) {
#if defined(_WIN32)
    (void)_putenv_s(name, value != nullptr ? value : "");
#else
    if (value == nullptr || value[0] == '\0') {
        (void)unsetenv(name);
    } else {
        (void)setenv(name, value, 1);
    }
#endif
}

class ScopedEnvRestore {
public:
    explicit ScopedEnvRestore(const char* name) : name_(name) {
        if (const char* cur = std::getenv(name); cur != nullptr) {
            had_old_ = true;
            old_val_ = cur;
        }
    }

    ~ScopedEnvRestore() {
        if (had_old_) {
            set_test_env(name_.c_str(), old_val_.c_str());
        } else {
            set_test_env(name_.c_str(), nullptr);
        }
    }

private:
    std::string name_;
    bool had_old_ = false;
    std::string old_val_;
};

struct FakeU6Clock {
    std::int64_t now_ns = 2'000'000'000LL;
    void advance_ms(double ms) noexcept {
        now_ns += static_cast<std::int64_t>(ms * 1'000'000.0);
    }
    static std::int64_t get_ns(void* ctx) noexcept {
        return static_cast<const FakeU6Clock*>(ctx)->now_ns;
    }
};

// ---- 1. 运行期 PETIT_LOG_LEVEL 动态开关与 PETIT_DBG_LOG 零求值门控 ----

PETIT_TEST(RuntimeLogLevelParsingEnvSyncAndZeroEvalDebugMacro) {
    ScopedEnvRestore env_guard("PETIT_LOG_LEVEL");
    const LogLevel saved_level = runtime_log_level();
    auto restore_level = make_scope_guard([&]() { set_runtime_log_level(saved_level); });

    EXPECT_EQ(parse_log_level("debug", LogLevel::Error), LogLevel::Debug);
    EXPECT_EQ(parse_log_level("  DEBUG ", LogLevel::Error), LogLevel::Debug);
    EXPECT_EQ(parse_log_level("Info", LogLevel::Error), LogLevel::Info);
    EXPECT_EQ(parse_log_level("warn", LogLevel::Info), LogLevel::Warn);
    EXPECT_EQ(parse_log_level("WARNING", LogLevel::Info), LogLevel::Warn);
    EXPECT_EQ(parse_log_level("error", LogLevel::Info), LogLevel::Error);
    EXPECT_EQ(parse_log_level("ERR", LogLevel::Info), LogLevel::Error);
    EXPECT_EQ(parse_log_level("", LogLevel::Warn), LogLevel::Warn);
    EXPECT_EQ(parse_log_level("verbose_unknown", LogLevel::Warn), LogLevel::Warn);

    // 环境变量切为 info：Debug 关闭，PETIT_DBG_LOG 短路零求值零分配。
    set_test_env("PETIT_LOG_LEVEL", "info");
    EXPECT_EQ(sync_runtime_log_level_from_env(), LogLevel::Info);
    EXPECT_EQ(runtime_log_level(), LogLevel::Info);
    EXPECT_FALSE(is_debug_log_enabled());
    EXPECT_FALSE(is_log_enabled(LogLevel::Debug));
    EXPECT_TRUE(is_log_enabled(LogLevel::Info));
    EXPECT_TRUE(is_log_enabled(LogLevel::Ok));
    EXPECT_TRUE(is_log_enabled(LogLevel::Warn));
    EXPECT_TRUE(is_log_enabled(LogLevel::Error));

    std::vector<std::string> lines;
    TaskContext ctx{};
    ctx.log = [&](std::string_view l) { lines.emplace_back(l); };

    int eval_count = 0;
    auto build_dbg_msg = [&]() -> std::string {
        ++eval_count;
        return "expensive_debug_payload";
    };

    PETIT_DBG_LOG(ctx, build_dbg_msg());
    EXPECT_EQ(eval_count, 0);
    EXPECT_TRUE(lines.empty());

    // 动态切为 debug：无需重编即可在 Release/Debug 双构建启用 DEBUG 日志。
    set_test_env("PETIT_LOG_LEVEL", "DEBUG");
    EXPECT_EQ(sync_runtime_log_level_from_env(), LogLevel::Debug);
    EXPECT_TRUE(is_debug_log_enabled());

    PETIT_DBG_LOG(ctx, build_dbg_msg());
    EXPECT_EQ(eval_count, 1);
    EXPECT_EQ(lines.size(), std::size_t{1});
    EXPECT_EQ(lines[0], "@@PETIT:DEBUG@@ expensive_debug_payload");

    // 强类型级别发射走 ProtocolEmitter::emit_level_log，不再手拼 [warn]/[err]。
    lines.clear();
    petit::detail::emit_info(ctx, "hello info");
    petit::detail::emit_ok(ctx, "hello ok");
    petit::detail::emit_warn(ctx, "hello warn");
    petit::detail::emit_err(ctx, "hello err");
    EXPECT_EQ(lines.size(), std::size_t{4});
    EXPECT_EQ(lines[0], "@@PETIT:INFO@@ hello info");
    EXPECT_EQ(lines[1], "@@PETIT:OK@@ hello ok");
    EXPECT_EQ(lines[2], "@@PETIT:WARN@@ hello warn");
    EXPECT_EQ(lines[3], "@@PETIT:ERR@@ hello err");

    // 切到 warn：Info/Ok/Debug 被运行期过滤，仅 Warn/Error 放行。
    set_test_env("PETIT_LOG_LEVEL", "warning");
    EXPECT_EQ(sync_runtime_log_level_from_env(), LogLevel::Warn);
    lines.clear();
    PETIT_DBG_LOG(ctx, build_dbg_msg());
    petit::detail::emit_info(ctx, "dropped info");
    petit::detail::emit_ok(ctx, "dropped ok");
    petit::detail::emit_warn(ctx, "kept warn");
    petit::detail::emit_err(ctx, "kept err");
    EXPECT_EQ(eval_count, 1);
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_EQ(lines[0], "@@PETIT:WARN@@ kept warn");
    EXPECT_EQ(lines[1], "@@PETIT:ERR@@ kept err");

    // 未绑定 emitter/log 时安全空操作不崩溃。
    TaskContext unbound{};
    petit::detail::emit_warn(unbound, "no_sink_warn");
    PETIT_DBG_LOG(unbound, "no_sink_dbg");

    // 从 PETIT_LOG_LEVEL=debug 清空环境变量后，sync_runtime_log_level_from_env() 必须回落默认级别。
    set_test_env("PETIT_LOG_LEVEL", "debug");
    EXPECT_EQ(sync_runtime_log_level_from_env(), LogLevel::Debug);
    set_test_env("PETIT_LOG_LEVEL", nullptr);
    EXPECT_EQ(sync_runtime_log_level_from_env(), default_runtime_log_level());
    EXPECT_EQ(runtime_log_level(), default_runtime_log_level());
}

// ---- 2. [ctx r=<n> s=<stage>] 条件插入、脱敏保持与 OpTracer 阶段联动 ----

PETIT_TEST(StructuredLogContextPrefixAndOpTracerStageSync) {
    const LogLevel saved_level = runtime_log_level();
    auto restore_level = make_scope_guard([&]() { set_runtime_log_level(saved_level); });
    set_runtime_log_level(LogLevel::Debug);

    std::vector<std::string> lines;
    ProtocolEmitter emitter([&](std::string_view l) { lines.emplace_back(l); });

    // 无 round / op_stage 上下文时绝不插入 [ctx ...]，100% 兼容既有单测。
    EXPECT_EQ(current_log_context_depth(), std::size_t{0});
    emitter.emit_level_log(LogLevel::Debug, "plain dbg");
    emitter.emit_level_log(LogLevel::Warn, "plain warn");
    emitter.emit_level_log(LogLevel::Error, "plain err");
    emitter.emit_level_log(LogLevel::Info, "plain info");
    EXPECT_EQ(lines.size(), std::size_t{4});
    EXPECT_EQ(lines[0], "@@PETIT:DEBUG@@ plain dbg");
    EXPECT_EQ(lines[1], "@@PETIT:WARN@@ plain warn");
    EXPECT_EQ(lines[2], "@@PETIT:ERR@@ plain err");
    EXPECT_EQ(lines[3], "@@PETIT:INFO@@ plain info");

    // 仅 round_index >= 0：只写 r=<n>，Info/Ok 不插入。
    lines.clear();
    {
        const ScopedLogRound r(3);
        emitter.emit_level_log(LogLevel::Warn, "only round");
        emitter.emit_level_log(LogLevel::Info, "info no ctx");
        emitter.emit_level_log(LogLevel::Ok, "ok no ctx");
    }
    EXPECT_EQ(lines.size(), std::size_t{3});
    EXPECT_EQ(lines[0], "@@PETIT:WARN@@ [ctx r=3] only round");
    EXPECT_EQ(lines[1], "@@PETIT:INFO@@ info no ctx");
    EXPECT_EQ(lines[2], "@@PETIT:OK@@ ok no ctx");

    // 仅 op_stage 非空：只写 s=<stage>。
    lines.clear();
    {
        const ScopedLogStage st("cast");
        emitter.emit_level_log(LogLevel::Error, "only stage");
    }
    EXPECT_EQ(lines.size(), std::size_t{1});
    EXPECT_EQ(lines[0], "@@PETIT:ERR@@ [ctx s=cast] only stage");

    // 同时存在 round + op_stage，并保持敏感信息脱敏。
    lines.clear();
    {
        const ScopedLogRound r(7);
        const ScopedLogStage st("cook_round");
        emitter.emit_level_log(LogLevel::Debug, "token=secret_dbg_999");
        emitter.emit_level_log(LogLevel::Warn, "api_key=sk_plain_123456");
    }
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_EQ(lines[0], "@@PETIT:DEBUG@@ [ctx r=7 s=cook_round] token=[REDACTED_SECRET]");
    EXPECT_EQ(lines[1], "@@PETIT:WARN@@ [ctx r=7 s=cook_round] api_key=[REDACTED_SECRET]");

    // RoundScope 与 ScopedOpSpan 联动：业务阶段 Span 自动同步 op_stage，叶操作 Touch/Capture 不覆盖。
    lines.clear();
    FakeU6Clock clk;
    OperationTracer tracer("PetitAutoCraft", "PetitAutoCraft", "craft_shop", {}, &FakeU6Clock::get_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);
    {
        RoundScope round(tracer);
        EXPECT_EQ(current_log_context().round_index, 1);
        {
            ScopedOpSpan act(OpCategory::Action, "craft_batch");
            EXPECT_EQ(act.stage(), std::string_view("craft_batch"));
            EXPECT_EQ(current_log_context().op_stage, std::string_view("craft_batch"));
            {
                ScopedOpSpan leaf(OpCategory::Touch, "click");
                EXPECT_EQ(current_log_context().op_stage, std::string_view("craft_batch"));
                emitter.emit_level_log(LogLevel::Warn, "inside leaf");
            }
            clk.advance_ms(12.0);
        }
        EXPECT_TRUE(current_log_context().op_stage.empty());
    }
    EXPECT_EQ(current_log_context_depth(), std::size_t{0});
    EXPECT_EQ(lines.size(), std::size_t{1});
    EXPECT_EQ(lines[0], "@@PETIT:WARN@@ [ctx r=1 s=craft_batch] inside leaf");
}

// ---- 3. trace_id / span_id hex 过滤与透出到 round_metrics / task_timing ----

PETIT_TEST(HexIdSanitizationAndTracePropagationToOpTracerJson) {
    EXPECT_EQ(sanitize_hex_id("0123456789ABCDEFabcdef0123456789", kMaxTraceIdLen),
              "0123456789abcdefabcdef0123456789");
    EXPECT_EQ(sanitize_hex_id("  A1B2C3D4E5F60718 \n", kMaxSpanIdLen),
              "a1b2c3d4e5f60718");
    // 纯 hex 超长时截断至 max_len。
    EXPECT_EQ(sanitize_hex_id("0123456789abcdef0123456789abcdef", 16),
              "0123456789abcdef");
    // 非法字符/注入/疑似 PII 整串置空，零残留。
    EXPECT_EQ(sanitize_hex_id("deadbeef;drop", 32), "");
    EXPECT_EQ(sanitize_hex_id("uid=123456789", 32), "");
    EXPECT_EQ(sanitize_hex_id("dead-beef", 32), "");
    EXPECT_EQ(sanitize_hex_id("abcd\"}\ninject", 32), "");
    EXPECT_EQ(sanitize_hex_id("", 32), "");
    EXPECT_EQ(sanitize_hex_id("abcdef", 0), "");

    FakeU6Clock clk;
    std::vector<JsonValue> metrics;
    ProtocolEmitter emitter([&](std::string_view line) {
        if (starts_with(line, kPrefixMetric)) {
            auto parsed = parse_json(line.substr(kPrefixMetric.size()));
            if (parsed.ok() && parsed.value.is_object()) {
                metrics.push_back(std::move(parsed.value));
            }
        }
    });

    // (a) 合法 trace_id / span_id 透出到 round_metrics 与 task_timing。
    const std::string raw_trace = "00112233445566778899AABBCCDDEEFF";
    const std::string raw_span = "ABCDEF0123456789";
    {
        const ScopedLogContext ctx("run-u6", "PetitAutoCooking", "inst-u6", 1, -1, {}, raw_trace, raw_span);
        OperationTracer tracer("PetitAutoCooking", "PetitAutoCooking", "craft_shop",
                               emitter, &FakeU6Clock::get_ns, &clk);
        ScopedOpTracerBinding bind(&tracer);
        {
            RoundScope round(tracer);
            ScopedOpSpan sp(OpCategory::Action, "cook");
            clk.advance_ms(25.0);
        }
        EXPECT_TRUE(tracer.flush_task_timing());
    }
    EXPECT_EQ(metrics.size(), std::size_t{2});
    EXPECT_EQ(metrics[0].find("event")->as_string(), "round_metrics");
    EXPECT_EQ(metrics[0].find("trace_id")->as_string(), "00112233445566778899aabbccddeeff");
    EXPECT_EQ(metrics[0].find("span_id")->as_string(), "abcdef0123456789");
    EXPECT_EQ(metrics[1].find("event")->as_string(), "task_timing");
    EXPECT_EQ(metrics[1].find("trace_id")->as_string(), "00112233445566778899aabbccddeeff");
    EXPECT_EQ(metrics[1].find("span_id")->as_string(), "abcdef0123456789");

    // (b) 含脏字符的 trace_id / span_id 严禁落入 JSON（零 PII 漏出）。
    metrics.clear();
    const std::string dirty_trace = "uid:987654321";
    const std::string dirty_span = "bad_span!";
    {
        const ScopedLogContext ctx("run-u6-dirty", "PetitAutoCooking", "inst-2", 1, -1, {}, dirty_trace, dirty_span);
        OperationTracer tracer("PetitAutoCooking", "PetitAutoCooking", "craft_shop",
                               emitter, &FakeU6Clock::get_ns, &clk);
        ScopedOpTracerBinding bind(&tracer);
        {
            RoundScope round(tracer);
            clk.advance_ms(10.0);
        }
        EXPECT_TRUE(tracer.flush_task_timing());
    }
    EXPECT_EQ(metrics.size(), std::size_t{2});
    EXPECT_TRUE(metrics[0].find("trace_id") == nullptr);
    EXPECT_TRUE(metrics[0].find("span_id") == nullptr);
    EXPECT_TRUE(metrics[1].find("trace_id") == nullptr);
    EXPECT_TRUE(metrics[1].find("span_id") == nullptr);
}

// ---- 4. run_guarded_action 入口同步 PETIT_LOG_LEVEL / PETIT_TRACE_ID / PETIT_SPAN_ID / PETIT_RUN_ID ----

struct U6MockMaa {
    int tasker = 1;
    int ctrl = 2;
    int ctx = 3;
    std::vector<std::uint8_t> img;
    std::string ocr_json;
} g_u6_maa;

MaaCtrlId MAA_CALL u6_c4(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL u6_c1(MaaController*, int32_t) { return 1; }
MaaCtrlId MAA_CALL u6_sw(MaaController*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL u6_cs(MaaController*, const char*) { return 1; }
MaaCtrlId MAA_CALL u6_sc(MaaController*) { return 1; }
MaaStatus MAA_CALL u6_wt(const MaaController*, MaaCtrlId) { return MaaStatus_Succeeded; }
MaaBool MAA_CALL u6_ci(const MaaController*, MaaImageBuffer*) { return g_u6_maa.img.empty() ? 0 : 1; }
MaaBool MAA_CALL u6_rs(const MaaController*, int32_t* w, int32_t* h) {
    if (w) *w = 1280;
    if (h) *h = 720;
    return 1;
}
MaaBool MAA_CALL u6_in(const MaaController*, MaaStringBuffer*) { return 0; }
MaaImageBuffer* MAA_CALL u6_ic(void) { return reinterpret_cast<MaaImageBuffer*>(&g_u6_maa.img); }
void MAA_CALL u6_id(MaaImageBuffer*) {}
MaaBool MAA_CALL u6_ie(const MaaImageBuffer*) { return g_u6_maa.img.empty() ? 1 : 0; }
int32_t MAA_CALL u6_i16(const MaaImageBuffer*) { return 16; }
int32_t MAA_CALL u6_i3(const MaaImageBuffer*) { return 3; }
void* MAA_CALL u6_ir(const MaaImageBuffer*) { return g_u6_maa.img.empty() ? nullptr : g_u6_maa.img.data(); }
MaaBool MAA_CALL u6_is(MaaImageBuffer*, void*, int32_t, int32_t, int32_t) { return 1; }
MaaStringBuffer* MAA_CALL u6_sc2(void) { return reinterpret_cast<MaaStringBuffer*>(&g_u6_maa.ctx); }
void MAA_CALL u6_sd(MaaStringBuffer*) {}
MaaBool MAA_CALL u6_se(const MaaStringBuffer*) { return g_u6_maa.ocr_json.empty() ? 1 : 0; }
const char* MAA_CALL u6_sg(const MaaStringBuffer*) { return g_u6_maa.ocr_json.c_str(); }
MaaSize MAA_CALL u6_ss(const MaaStringBuffer*) { return g_u6_maa.ocr_json.size(); }
MaaTasker* MAA_CALL u6_gt(const MaaContext*) { return reinterpret_cast<MaaTasker*>(&g_u6_maa.tasker); }
MaaRecoId MAA_CALL u6_rc(MaaContext*, const char*, const char*, const MaaImageBuffer*) {
    return g_u6_maa.ocr_json.empty() ? 0 : 101;
}
MaaController* MAA_CALL u6_gc(const MaaTasker*) { return reinterpret_cast<MaaController*>(&g_u6_maa.ctrl); }
MaaResource* MAA_CALL u6_gr(const MaaTasker*) { return nullptr; }
MaaBool MAA_CALL u6_gd(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*,
                       MaaBool*, MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) {
    return g_u6_maa.ocr_json.empty() ? 0 : 1;
}
MaaTaskId MAA_CALL u6_st(MaaTasker*) { return 1; }
MaaBool MAA_CALL u6_sp(const MaaTasker*) { return 0; }
MaaBool MAA_CALL u6_ro(MaaResource*, MaaResOption, MaaOptionValue, MaaOptionValueSize) { return 1; }

MaaApiTable make_u6_mock_api() {
    MaaApiTable t{};
    t.ControllerPostTouchDown = u6_c4; t.ControllerPostTouchMove = u6_c4; t.ControllerPostTouchUp = u6_c1;
    t.ControllerPostSwipeV2 = u6_sw; t.ControllerPostClickKey = u6_c1; t.ControllerPostInputText = u6_cs;
    t.ControllerPostStartApp = u6_cs; t.ControllerPostScreencap = u6_sc; t.ControllerWait = u6_wt;
    t.ControllerCachedImage = u6_ci; t.ControllerGetResolution = u6_rs; t.ControllerGetInfo = u6_in;
    t.ImageBufferCreate = u6_ic; t.ImageBufferDestroy = u6_id; t.ImageBufferIsEmpty = u6_ie;
    t.ImageBufferWidth = u6_i16; t.ImageBufferHeight = u6_i16; t.ImageBufferChannels = u6_i3;
    t.ImageBufferGetRawData = u6_ir; t.ImageBufferSetRawData = u6_is;
    t.StringBufferCreate = u6_sc2; t.StringBufferDestroy = u6_sd; t.StringBufferIsEmpty = u6_se;
    t.StringBufferGet = u6_sg; t.StringBufferSize = u6_ss;
    t.ContextGetTasker = u6_gt; t.ContextRunRecognitionDirect = u6_rc; t.ContextRunRecognition = u6_rc;
    t.TaskerGetController = u6_gc; t.TaskerGetResource = u6_gr; t.TaskerGetRecognitionDetail = u6_gd;
    t.TaskerPostStop = u6_st; t.TaskerStopping = u6_sp; t.ResourceSetOption = u6_ro;
    return t;
}

PETIT_TEST(GuardedActionSyncsEnvLogLevelAndTraceIdsEndToEnd) {
    ScopedEnvRestore g_lvl("PETIT_LOG_LEVEL");
    ScopedEnvRestore g_tr("PETIT_TRACE_ID");
    ScopedEnvRestore g_sp("PETIT_SPAN_ID");
    ScopedEnvRestore g_run("PETIT_RUN_ID");
    const LogLevel saved_level = runtime_log_level();
    auto restore_level = make_scope_guard([&]() { set_runtime_log_level(saved_level); });

    const MaaApiTable api = make_u6_mock_api();
    g_u6_maa.img.assign(16u * 16u * 3u, 80u);
    std::vector<std::string> lines;
    auto cb = [](const char* line, int, void* ud) {
        if (line && ud) static_cast<std::vector<std::string>*>(ud)->emplace_back(line);
    };
    agent_rt::AgentRuntime rt{};
    rt.api = &api;
    rt.log_sink = {cb, &lines};
    auto* fake_ctx = reinterpret_cast<MaaContext*>(&g_u6_maa.ctx);

    set_test_env("PETIT_LOG_LEVEL", "debug");
    set_test_env("PETIT_TRACE_ID", "AA11BB22CC33DD44EE55FF6677889900");
    set_test_env("PETIT_SPAN_ID", "11223344AABBCCDD");
    set_test_env("PETIT_RUN_ID", "run-u6-env");

    std::string seen_exec, seen_trace, seen_span;
    const MaaBool ok1 = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitAutoCraft", false,
        [&](TaskContext& ctx, std::string_view) {
            const auto& snap = current_log_context();
            seen_exec = std::string(snap.execution_id);
            seen_trace = std::string(snap.trace_id);
            seen_span = std::string(snap.span_id);
            PETIT_OP_ROUND(ctx);
            PETIT_OP_SPAN(OpCategory::Action, "u6_probe");
            PETIT_DBG_LOG(ctx, "runtime_debug_active");
            return true;
        },
        true);
    EXPECT_EQ(ok1, 1);
    EXPECT_EQ(seen_exec, "run-u6-env");
    EXPECT_EQ(seen_trace, "aa11bb22cc33dd44ee55ff6677889900");
    EXPECT_EQ(seen_span, "11223344aabbccdd");

    bool saw_dbg_ctx = false;
    bool saw_round_trace = false;
    bool saw_timing_trace = false;
    for (const auto& l : lines) {
        if (l == "@@PETIT:DEBUG@@ [ctx r=1 s=u6_probe] runtime_debug_active") {
            saw_dbg_ctx = true;
        }
        if (starts_with(l, kPrefixMetric)) {
            auto p = parse_json(l.substr(kPrefixMetric.size()));
            if (p.ok() && p.value.is_object()) {
                const auto* ev = p.value.find("event");
                const auto* tr = p.value.find("trace_id");
                const auto* sp = p.value.find("span_id");
                if (ev && tr && sp &&
                    tr->as_string() == "aa11bb22cc33dd44ee55ff6677889900" &&
                    sp->as_string() == "11223344aabbccdd") {
                    if (ev->as_string() == "round_metrics") saw_round_trace = true;
                    if (ev->as_string() == "task_timing") saw_timing_trace = true;
                }
            }
        }
    }
    EXPECT_TRUE(saw_dbg_ctx);
    EXPECT_TRUE(saw_round_trace);
    EXPECT_TRUE(saw_timing_trace);

    // 切回 info 后，下一次任务入口立即关闭 DEBUG 且零求值。
    lines.clear();
    set_test_env("PETIT_LOG_LEVEL", "info");
    int dbg_evals = 0;
    const MaaBool ok2 = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitAutoCraft", false,
        [&](TaskContext& ctx, std::string_view) {
            PETIT_DBG_LOG(ctx, [&]() {
                ++dbg_evals;
                return std::string("must_not_eval");
            }());
            return true;
        },
        true);
    EXPECT_EQ(ok2, 1);
    EXPECT_EQ(dbg_evals, 0);

    // 验证 AgentRuntime::init_from_config 绑定的 Logger sink 对敏感凭据同样脱敏。
    lines.clear();
    auto restore_logger = make_scope_guard([]() {
        Logger::instance().clear_sink();
        perception::onnx::ModelDiagnostics::instance().clear_emitter();
        common::clear_managed_runtime_env();
    });
    rt.init_from_config({}, R"({"PETIT_LOG_LEVEL":"debug"})");
    Logger::instance().log(LogLevel::Debug, "blueprint-snap", "snap_err token=secret_snap_tok_888", true);
    bool saw_redacted_logger = false;
    for (const auto& l : lines) {
        EXPECT_TRUE(l.find("secret_snap_tok_888") == std::string::npos);
        if (l == "[blueprint-snap] snap_err token=[REDACTED_SECRET]") {
            saw_redacted_logger = true;
        }
    }
    EXPECT_TRUE(saw_redacted_logger);
}

// ---- 5. L0 common::mask_bottom_right_uid 多分辨率几何精度与 Alpha 通道校验 ----

PETIT_TEST(UidMaskSpecGeometryMultiResolutionAndAlphaChannel) {
    EXPECT_EQ(kUidMaskRefWidth, 1280);
    EXPECT_EQ(kUidMaskRefHeight, 720);
    EXPECT_EQ(kUidMaskMinX720, 1010);
    EXPECT_EQ(kUidMaskMinY720, 675);

    struct Case {
        int w;
        int h;
        int ex;
        int ey;
        int ew;
        int eh;
    };
    const std::vector<Case> cases = {
        {1280, 720, 1010, 675, 270, 45},
        {1920, 1080, 1515, 1012, 405, 68},
        {2560, 1440, 2020, 1350, 540, 90},
        {2400, 1080, 1893, 1012, 507, 68},
        {0, 720, 0, 0, 0, 0},
        {1280, 0, 0, 0, 0, 0},
        {-10, 100, 0, 0, 0, 0},
    };
    for (const auto& c : cases) {
        const Rect r = compute_uid_mask_rect(c.w, c.h);
        EXPECT_EQ(r.x, c.ex);
        EXPECT_EQ(r.y, c.ey);
        EXPECT_EQ(r.w, c.ew);
        EXPECT_EQ(r.h, c.eh);
    }

    // BGRA32：UID 区域内清为纯黑不透明 (0,0,0,255)，紧邻外侧边界像素与原 Alpha 完整保留。
    {
        Image bgra(2400, 1080, PixelFormat::BGRA32, 0);
        for (int y = 0; y < bgra.height(); ++y) {
            auto* row = bgra.row(y);
            for (int x = 0; x < bgra.width(); ++x) {
                auto* p = row + static_cast<std::size_t>(x) * 4u;
                p[0] = 40; p[1] = 80; p[2] = 120; p[3] = 123;
            }
        }
        common::mask_bottom_right_uid(bgra);
        const Rect r = compute_uid_mask_rect(2400, 1080);

        const auto* in_tl = bgra.ptr(r.x, r.y);
        EXPECT_EQ(in_tl[0], 0u); EXPECT_EQ(in_tl[1], 0u); EXPECT_EQ(in_tl[2], 0u); EXPECT_EQ(in_tl[3], 255u);
        const auto* in_br = bgra.ptr(2399, 1079);
        EXPECT_EQ(in_br[0], 0u); EXPECT_EQ(in_br[1], 0u); EXPECT_EQ(in_br[2], 0u); EXPECT_EQ(in_br[3], 255u);

        const auto* out_l = bgra.ptr(r.x - 1, r.y);
        EXPECT_EQ(out_l[0], 40u); EXPECT_EQ(out_l[1], 80u); EXPECT_EQ(out_l[2], 120u); EXPECT_EQ(out_l[3], 123u);
        const auto* out_t = bgra.ptr(r.x, r.y - 1);
        EXPECT_EQ(out_t[0], 40u); EXPECT_EQ(out_t[1], 80u); EXPECT_EQ(out_t[2], 120u); EXPECT_EQ(out_t[3], 123u);
    }

    // BGR24 + radiant_screenshot 委托入口一致性检查。
    {
        Image bgr(1280, 720, PixelFormat::BGR24, 99);
        petit::mask_bottom_right_uid(bgr);
        EXPECT_EQ(bgr.ptr(1010, 675)[0], 0u);
        EXPECT_EQ(bgr.ptr(1010, 675)[1], 0u);
        EXPECT_EQ(bgr.ptr(1010, 675)[2], 0u);
        EXPECT_EQ(bgr.ptr(1279, 719)[2], 0u);
        EXPECT_EQ(bgr.ptr(1009, 675)[0], 99u);
        EXPECT_EQ(bgr.ptr(1010, 674)[1], 99u);
    }

    // Gray8 单通道同样安全涂黑不越界。
    {
        Image gray(1280, 720, PixelFormat::Gray8, 77);
        common::mask_bottom_right_uid(gray);
        EXPECT_EQ(gray.ptr(1010, 675)[0], 0u);
        EXPECT_EQ(gray.ptr(1009, 675)[0], 77u);
    }

    // 手机标题栏 UID 几何（anchor=[0, 1] 整数外扩）与双区 fail-closed 诊断涂黑。
    EXPECT_EQ(kPhoneUidMaskX720, 96);
    EXPECT_EQ(kPhoneUidMaskY720, 148);
    EXPECT_EQ(kPhoneUidMaskW720, 184);
    EXPECT_EQ(kPhoneUidMaskH720, 48);
    const std::vector<Case> phone_cases = {
        {1280, 720, 96, 148, 184, 48},
        {640, 360, 48, 74, 92, 24},
        {1920, 1080, 144, 222, 276, 72},
        {2560, 1440, 192, 296, 368, 96},
        {2400, 1080, 144, 222, 276, 72},
        {0, 720, 0, 0, 0, 0},
        {1280, 0, 0, 0, 0, 0},
    };
    for (const auto& c : phone_cases) {
        const Rect r = compute_phone_uid_mask_rect(c.w, c.h);
        EXPECT_EQ(r.x, c.ex);
        EXPECT_EQ(r.y, c.ey);
        EXPECT_EQ(r.w, c.ew);
        EXPECT_EQ(r.h, c.eh);
    }
    {
        Image empty_img;
        EXPECT_FALSE(common::mask_diagnostic_uid_regions(empty_img));

        Image diag(1280, 720, PixelFormat::BGR24, 150);
        EXPECT_TRUE(common::mask_diagnostic_uid_regions(diag, false));
        // 右下角与手机标题栏均被涂黑，紧邻外侧保持原像素。
        EXPECT_EQ(diag.ptr(1010, 675)[0], 0u);
        EXPECT_EQ(diag.ptr(1279, 719)[2], 0u);
        EXPECT_EQ(diag.ptr(96, 148)[0], 0u);
        EXPECT_EQ(diag.ptr(279, 195)[2], 0u);
        EXPECT_EQ(diag.ptr(95, 148)[0], 150u);
        EXPECT_EQ(diag.ptr(280, 195)[0], 150u);
        EXPECT_EQ(diag.ptr(96, 147)[0], 150u);
        EXPECT_EQ(diag.ptr(96, 196)[0], 150u);

        Image keepsake(1280, 720, PixelFormat::BGR24, 150);
        EXPECT_TRUE(common::mask_diagnostic_uid_regions(keepsake, true));
        EXPECT_EQ(keepsake.ptr(1010, 675)[0], 0u);
        EXPECT_EQ(keepsake.ptr(96, 148)[0], 150u);
    }
}

// ---- 6. parse_proc_statm_rss_kib、cpu_cluster_strategy_name 与 action_diag_summary 契约验证 ----

std::vector<std::uint8_t> build_u6_two_class_bpbk() {
    auto push_le32 = [](std::vector<std::uint8_t>& buf, std::uint32_t v) {
        buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
        buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
        buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
    };
    auto push_le16 = [](std::vector<std::uint8_t>& buf, std::uint16_t v) {
        buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
        buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    };
    std::vector<std::uint8_t> out;
    out.insert(out.end(), {'B', 'P', 'B', 'K'});
    const std::string meta = R"({"template_ids":["t0","t1"],"item_ids":[1,2]})";
    push_le32(out, 1u);
    push_le32(out, 2u);
    push_le32(out, 128u);
    push_le32(out, static_cast<std::uint32_t>(meta.size()));
    out.insert(out.end(), meta.begin(), meta.end());
    for (int cls = 0; cls < 2; ++cls) {
        for (int d = 0; d < 128; ++d) {
            push_le16(out, BackpackPrototypeBank::fp32_to_fp16(d == cls ? 1.0f : 0.0f));
        }
    }
    return out;
}

Image make_u6_backpack_test_frame() {
    Image img(200, 100, PixelFormat::BGR24);
    img.fill_bgr(215, 224, 232);
    for (int y = 26; y < 74; ++y) {
        for (int x = 26; x < 74; ++x) {
            img.set_bgr(x, y,
                        static_cast<std::uint8_t>((x * 7) & 0xFF),
                        static_cast<std::uint8_t>(30 + (y * 5) % 190),
                        static_cast<std::uint8_t>(220 - ((x - 26) * 3)));
        }
    }
    return img;
}

PETIT_TEST(ProcStatmRssParserAndCpuClusterStrategyName) {
    // 1. cpu_cluster_strategy_name：覆盖全部枚举值及非法值回退，并验证 constexpr 可编译期求值。
    static_assert(std::string_view(cpu_cluster_strategy_name(CpuClusterStrategy::None)) == "none");
    static_assert(std::string_view(cpu_cluster_strategy_name(CpuClusterStrategy::MidTierExcludePrimeAndLittle)) ==
                  "mid_tier");
    static_assert(std::string_view(cpu_cluster_strategy_name(CpuClusterStrategy::BigTierExcludeLittle)) == "big_tier");
    EXPECT_EQ(std::string(cpu_cluster_strategy_name(CpuClusterStrategy::None)), "none");
    EXPECT_EQ(std::string(cpu_cluster_strategy_name(CpuClusterStrategy::MidTierExcludePrimeAndLittle)), "mid_tier");
    EXPECT_EQ(std::string(cpu_cluster_strategy_name(CpuClusterStrategy::BigTierExcludeLittle)), "big_tier");
    EXPECT_EQ(std::string(cpu_cluster_strategy_name(static_cast<CpuClusterStrategy>(99))), "none");

    // 2. parse_proc_statm_rss_kib：合法 4KiB/16KiB/512B/0 页与零页大小/畸形/溢出输入。
    {
        const auto rss_4k = agent_rt::parse_proc_statm_rss_kib("123456 2500 1000 10 0 800 0\n", 4096u);
        EXPECT_TRUE(rss_4k.has_value());
        EXPECT_EQ(*rss_4k, std::uint64_t{10000});

        const auto rss_16k = agent_rt::parse_proc_statm_rss_kib("5000 250 100 0 0 0 0", 16384u);
        EXPECT_TRUE(rss_16k.has_value());
        EXPECT_EQ(*rss_16k, std::uint64_t{4000});

        const auto rss_zero = agent_rt::parse_proc_statm_rss_kib("100 0 0 0 0 0 0", 4096u);
        EXPECT_TRUE(rss_zero.has_value());
        EXPECT_EQ(*rss_zero, std::uint64_t{0});

        const auto rss_ws = agent_rt::parse_proc_statm_rss_kib("  100\t10 ", 512u);
        EXPECT_TRUE(rss_ws.has_value());
        EXPECT_EQ(*rss_ws, std::uint64_t{5});
    }
    // 零页大小、畸形格式与整型溢出均返回 std::nullopt。
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("100 250 0", 0u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("", 4096u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("   \t\n ", 4096u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("100", 4096u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("abc 200", 4096u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("100 -5", 4096u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("100 200abc", 4096u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("100 99999999999999999999999999999", 4096u).has_value());
    EXPECT_FALSE(agent_rt::parse_proc_statm_rss_kib("100 18446744073709551615", 4096u).has_value());

    // 3. read_process_rss_kib 跨平台行为校验。
    const auto sampled = agent_rt::read_process_rss_kib();
#if defined(__linux__) || defined(__ANDROID__)
    EXPECT_TRUE(sampled.has_value() && *sampled > 0u);
#else
    EXPECT_FALSE(sampled.has_value());
#endif
}

PETIT_TEST(ActionDiagSummaryTopLevelZeroNumbersNestedDeltasExceptionSafetyAndLeafSkip) {
    ScopedEnvRestore g_tr("PETIT_TRACE_ID");
    ScopedEnvRestore g_sp("PETIT_SPAN_ID");
    ScopedEnvRestore g_ocr_cache("PETIT_OCR_CACHE");
    set_test_env("PETIT_TRACE_ID", "00112233445566778899aabbccddeeff");
    set_test_env("PETIT_SPAN_ID", "1122334455667788");
    set_test_env("PETIT_OCR_CACHE", "1");

    const MaaApiTable api = make_u6_mock_api();
    g_u6_maa.img.assign(16u * 16u * 3u, 96u);
    g_u6_maa.ocr_json = R"({"filtered":[{"text":"背包","score":0.98,"box":[1,1,10,10]}]})";
    auto restore_mock_ocr = make_scope_guard([]() { g_u6_maa.ocr_json.clear(); });

    std::vector<std::string> lines;
    auto cb = [](const char* line, int, void* ud) {
        if (line && ud) static_cast<std::vector<std::string>*>(ud)->emplace_back(line);
    };

    agent_rt::AgentRuntime rt{};
    rt.api = &api;
    rt.log_sink = {cb, &lines};
    auto* fake_ctx = reinterpret_cast<MaaContext*>(&g_u6_maa.ctx);

    // 配置合成背包模型与开启 VisionTelemetryObserver，并预先跑一轮预热计数以验证跨动作饱和差分不串数。
    BackpackPrototypeBank bp_bank;
    EXPECT_TRUE(bp_bank.load_bank_bytes(build_u6_two_class_bpbk()).ok());
    rt.coastal_ai.backpack_item_ai.set_bank(std::move(bp_bank));
    rt.coastal_ai.backpack_item_ai.set_infer_hook_for_test(
        [](const float*, std::vector<float>& emb, std::vector<float>& q, std::vector<float>& st, std::string&) -> bool {
            emb.assign(128u, 0.0f);
            emb[0] = 1.0f;
            q = {4.0f, -1.0f, -1.0f, -1.0f, -1.0f};
            st = {-2.0f, -2.0f, -2.0f, -2.0f};
            return true;
        });
    rt.coastal_ai.registry().telemetry_observer().set_emitter(
        ProtocolEmitter([](std::string_view) {}));
    rt.coastal_ai.registry().telemetry_observer().set_enabled(true);
    auto restore_obs = make_scope_guard([&]() {
        rt.coastal_ai.registry().telemetry_observer().set_enabled(false);
        rt.coastal_ai.registry().telemetry_observer().clear_emitter();
    });

    const Image bp_frame = make_u6_backpack_test_frame();
    const Rect filled_roi{10, 10, 80, 80};
    const Rect empty_roi{110, 10, 80, 80};
    // 动作前预热基线（必须被 run_guarded_action 入口差分扣掉，不得泄漏到本次动作汇报）。
    EXPECT_TRUE(rt.coastal_ai.backpack_item_ai.classify_crop(bp_frame.view(), filled_roi).has_value());
    EXPECT_TRUE(rt.coastal_ai.backpack_item_ai.classify_crop(bp_frame.view(), empty_roi).has_value());
    EXPECT_EQ(rt.coastal_ai.backpack_item_ai.stats().high_count, std::uint64_t{1});
    EXPECT_EQ(rt.coastal_ai.registry().telemetry_observer().stats(perception::onnx::ModelId::BackpackItem).observed_count,
              std::uint64_t{1});

    auto extract_diag_and_result = [&](std::vector<JsonValue>& diags_out, int& first_diag_idx, int& first_tr_idx) {
        diags_out.clear();
        first_diag_idx = -1;
        first_tr_idx = -1;
        for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
            const std::string& l = lines[static_cast<std::size_t>(i)];
            if (starts_with(l, kPrefixMetric)) {
                auto p = parse_json(std::string_view(l).substr(kPrefixMetric.size()));
                if (p.ok() && p.value.is_object()) {
                    const auto* ev = p.value.find("event");
                    if (ev && ev->is_string() && ev->as_string() == "action_diag_summary") {
                        if (first_diag_idx < 0) first_diag_idx = i;
                        diags_out.push_back(std::move(p.value));
                    }
                }
            } else if (starts_with(l, kPrefixTaskResult) && first_tr_idx < 0) {
                first_tr_idx = i;
            }
        }
    };

    auto assert_no_top_level_numbers_or_bools = [](const JsonValue& diag) {
        EXPECT_TRUE(diag.is_object());
        for (const auto& [k, v] : diag.as_object()) {
            (void)k;
            // 生死红线：顶层严禁出现任何数值或布尔字段（仅允许字符串与嵌套子对象），防止污染 Kotlin LiveRunMetrics 计数器。
            EXPECT_FALSE(v.is_number());
            EXPECT_FALSE(v.is_bool());
            EXPECT_TRUE(v.is_string() || v.is_object());
        }
    };

    // 场景 1：正常动作（含 OCR L3+L1、背包增量、视觉遥测增量与 trace_id/span_id）。
    lines.clear();
    const MaaBool ok1 = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitAutoCraft", false,
        [&](TaskContext& ctx, std::string_view) {
            Image ocr_img(16, 16, PixelFormat::BGR24, 120);
            perception::FramePerception fp;
            fp.reset_for_frame(ocr_img.view(), 1u);
            {
                perception::onnx::ScopedFramePerception scope(fp);
                (void)ctx.ocr->recognize(ocr_img.view(), Rect{0, 0, 16, 16}); // L3 + non_empty
                (void)ctx.ocr->recognize(ocr_img.view(), Rect{0, 0, 16, 16}); // L1 + non_empty
            }
            (void)rt.coastal_ai.backpack_item_ai.classify_crop(bp_frame.view(), empty_roi);
            (void)rt.coastal_ai.backpack_item_ai.classify_crop(bp_frame.view(), filled_roi);
            return true;
        },
        true);
    EXPECT_EQ(ok1, 1);

    std::vector<JsonValue> diags;
    int diag_idx = -1, tr_idx = -1;
    extract_diag_and_result(diags, diag_idx, tr_idx);
    EXPECT_EQ(diags.size(), std::size_t{1});
    EXPECT_TRUE(diag_idx >= 0 && tr_idx >= 0 && diag_idx < tr_idx);

    const JsonValue& d1 = diags[0];
    assert_no_top_level_numbers_or_bools(d1);
    EXPECT_EQ(d1.find("event")->as_string(), "action_diag_summary");
    EXPECT_EQ(d1.find("schema")->as_string(), "action_diag_v1");
    EXPECT_EQ(d1.find("task")->as_string(), "PetitAutoCraft");
    EXPECT_EQ(d1.find("action")->as_string(), "PetitAutoCraft");
    EXPECT_EQ(d1.find("trace_id")->as_string(), "00112233445566778899aabbccddeeff");
    EXPECT_EQ(d1.find("span_id")->as_string(), "1122334455667788");

    const auto* cpu_obj = d1.find("cpu");
    EXPECT_TRUE(cpu_obj != nullptr && cpu_obj->is_object());
    EXPECT_TRUE(cpu_obj->find("strategy") != nullptr && cpu_obj->find("strategy")->is_string());
    EXPECT_TRUE(cpu_obj->find("cores") != nullptr && cpu_obj->find("cores")->as_int() >= 1);
    EXPECT_TRUE(cpu_obj->find("big_cores") != nullptr && cpu_obj->find("big_cores")->as_int() >= 0);

    const auto* ocr_obj = d1.find("ocr");
    EXPECT_TRUE(ocr_obj != nullptr && ocr_obj->is_object());
    EXPECT_EQ(ocr_obj->find("calls")->as_int(), 2);
    EXPECT_EQ(ocr_obj->find("l1_hits")->as_int(), 1);
    EXPECT_EQ(ocr_obj->find("l2_hits")->as_int(), 0);
    EXPECT_EQ(ocr_obj->find("blank_skips")->as_int(), 0);
    EXPECT_EQ(ocr_obj->find("l3_calls")->as_int(), 1);
    EXPECT_EQ(ocr_obj->find("non_empty")->as_int(), 2);
    EXPECT_EQ(ocr_obj->find("failures")->as_int(), 0);

    // 背包统计必须仅反映本动作增量（empty=1, high=1，扣除了动作前基线）。
    const auto* bp_obj = d1.find("backpack");
    EXPECT_TRUE(bp_obj != nullptr && bp_obj->is_object());
    EXPECT_EQ(bp_obj->find("empty")->as_int(), 1);
    EXPECT_EQ(bp_obj->find("high")->as_int(), 1);
    EXPECT_EQ(bp_obj->find("uncertain")->as_int(), 0);
    EXPECT_EQ(bp_obj->find("failures")->as_int(), 0);
    EXPECT_EQ(bp_obj->find("circuit_open_trips")->as_int(), 0);
    EXPECT_NEAR(bp_obj->find("mean_margin")->as_double(), 1.0, 1e-3);
    EXPECT_FALSE(bp_obj->find("circuit_open")->as_bool(true));

    // vision_telemetry 仅列有非零增量的模型（backpack_item observed=1），无跨动作串数。
    const auto* vt_obj = d1.find("vision_telemetry");
    EXPECT_TRUE(vt_obj != nullptr && vt_obj->is_object());
    EXPECT_EQ(vt_obj->as_object().size(), std::size_t{1});
    const auto* vt_bp = vt_obj->find("backpack_item");
    EXPECT_TRUE(vt_bp != nullptr && vt_bp->is_object());
    EXPECT_EQ(vt_bp->find("observed")->as_int(), 1);

    // 场景 2：内层业务主动发射 TASK_RESULT -> 幂等守卫确保至多发射 1 次且严格先于 TASK_RESULT，且无增量时省略 ocr/backpack/vision_telemetry。
    lines.clear();
    const MaaBool ok2 = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitClaimMail", false,
        [](TaskContext& ctx, std::string_view) {
            ctx.emit_task_result(R"({"action":"PetitClaimMail","ok":true,"outcome":"SUCCEEDED"})");
            return true;
        },
        true);
    EXPECT_EQ(ok2, 1);
    extract_diag_and_result(diags, diag_idx, tr_idx);
    EXPECT_EQ(diags.size(), std::size_t{1});
    EXPECT_TRUE(diag_idx >= 0 && tr_idx >= 0 && diag_idx < tr_idx);
    assert_no_top_level_numbers_or_bools(diags[0]);
    EXPECT_TRUE(diags[0].find("ocr") == nullptr);
    EXPECT_TRUE(diags[0].find("backpack") == nullptr);
    EXPECT_TRUE(diags[0].find("vision_telemetry") == nullptr);

    // 场景 3：异常栈展开防 UAF 验证——先执行 1 次 OCR 再 throw，catch 路径必须安全读取 RAII 快照且先于 TASK_RESULT 发射。
    lines.clear();
    const MaaBool ok3 = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitAutoCraft", false,
        [](TaskContext& ctx, std::string_view) -> bool {
            Image ocr_img(16, 16, PixelFormat::BGR24, 150);
            (void)ctx.ocr->recognize(ocr_img.view(), Rect{0, 0, 16, 16});
            throw std::runtime_error("action_diag_exception_probe");
        },
        true);
    EXPECT_EQ(ok3, 0);
    extract_diag_and_result(diags, diag_idx, tr_idx);
    EXPECT_EQ(diags.size(), std::size_t{1});
    EXPECT_TRUE(diag_idx >= 0 && tr_idx >= 0 && diag_idx < tr_idx);
    assert_no_top_level_numbers_or_bools(diags[0]);
    EXPECT_TRUE(diags[0].find("ocr") != nullptr && diags[0].find("ocr")->find("calls")->as_int() == 1);

    // 场景 4：is_leaf_action == true 时必须跳过 action_diag_summary。
    lines.clear();
    const MaaBool ok4 = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitAutoCraft", false,
        [](TaskContext&, std::string_view) { return true; },
        /*emit_generic_ack=*/true,
        /*is_leaf_action=*/true);
    EXPECT_EQ(ok4, 1);
    extract_diag_and_result(diags, diag_idx, tr_idx);
    EXPECT_TRUE(diags.empty());
}

PETIT_TEST(StopRecheckOverridesStaleCacheOnEmptyCaptureAndException) {
    // 1. TaskContext::recheck_stopped 绕过陈旧 is_stopping 缓存直接复查 fresh 标志。
    TaskContext unit_ctx{};
    bool stale_flag = false;
    bool fresh_flag = true;
    unit_ctx.is_stopping = [&]() { return stale_flag; };
    unit_ctx.is_stopping_fresh = [&]() { return fresh_flag; };
    EXPECT_FALSE(unit_ctx.should_stop());
    EXPECT_TRUE(unit_ctx.recheck_stopped());

    // 2. 截帧期间收到停机信号：MaaFrameSource 应返回 ErrorCode::TaskCancelled，而非通用截帧失败。
    static std::atomic<int> g_stop_state{0};
    g_stop_state.store(0);
    MaaApiTable api = make_u6_mock_api();
    api.TaskerStopping = [](const MaaTasker*) -> MaaBool {
        return g_stop_state.load() != 0 ? 1 : 0;
    };
    api.ControllerWait = [](const MaaController*, MaaCtrlId) -> MaaStatus {
        g_stop_state.store(1);
        return MaaStatus_Failed;
    };

    std::vector<std::string> lines;
    auto cb = [](const char* line, int, void* ud) {
        if (line && ud) static_cast<std::vector<std::string>*>(ud)->emplace_back(line);
    };
    agent_rt::AgentRuntime rt{};
    rt.api = &api;
    rt.log_sink = {cb, &lines};
    auto* fake_ctx = reinterpret_cast<MaaContext*>(&g_u6_maa.ctx);

    ErrorCode cap_code = ErrorCode::None;
    const MaaBool cap_ok = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitAutoCraft", false,
        [&](TaskContext& ctx, std::string_view) {
            auto r = ctx.frames->capture();
            cap_code = r.code;
            return false;
        },
        true);
    EXPECT_EQ(cap_ok, 0);
    EXPECT_EQ(cap_code, ErrorCode::TaskCancelled);

    auto find_task_result_outcome = [&](std::string& out_outcome, std::string& out_err_code) -> bool {
        for (const auto& l : lines) {
            if (starts_with(l, kPrefixTaskResult)) {
                auto p = parse_json(std::string_view(l).substr(kPrefixTaskResult.size()));
                if (p.ok() && p.value.is_object()) {
                    out_outcome = p.value.find("outcome") ? p.value.find("outcome")->as_string() : "";
                    out_err_code = p.value.find("error_code") ? p.value.find("error_code")->as_string() : "";
                    return true;
                }
            }
        }
        return false;
    };
    std::string outcome, err_code;
    EXPECT_TRUE(find_task_result_outcome(outcome, err_code));
    EXPECT_EQ(outcome, "CANCELLED");
    EXPECT_EQ(err_code, "TASK_CANCELLED");

    // 3. 动作内部停机后抛异常：必须按 CANCELLED 收口而非误报 FAILED。
    lines.clear();
    g_stop_state.store(0);
    const MaaBool exc_ok = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitAutoCraft", false,
        [](TaskContext&, std::string_view) -> bool {
            g_stop_state.store(1);
            throw std::runtime_error("cancelled_mid_flight");
        },
        true);
    EXPECT_EQ(exc_ok, 0);
    outcome.clear();
    err_code.clear();
    EXPECT_TRUE(find_task_result_outcome(outcome, err_code));
    EXPECT_EQ(outcome, "CANCELLED");
    EXPECT_EQ(err_code, "TASK_CANCELLED");
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        } catch (...) {
            std::cerr << "[FAIL] " << tc.name << ": unknown exception\n";
            ++failed;
        }
    }
    if (failed > 0) {
        std::cerr << "[SUMMARY] test_u6_log_trace_uid_mask FAILED (" << passed << " passed, " << failed << " failed)\n";
        return 1;
    }
    std::cout << "[SUMMARY] test_u6_log_trace_uid_mask PASSED (" << passed << "/" << passed << ")\n";
    return 0;
}
