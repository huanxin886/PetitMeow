#include <atomic>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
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
MaaBool MAA_CALL u6_se(const MaaStringBuffer*) { return 1; }
const char* MAA_CALL u6_sg(const MaaStringBuffer*) { return ""; }
MaaSize MAA_CALL u6_ss(const MaaStringBuffer*) { return 0; }
MaaTasker* MAA_CALL u6_gt(const MaaContext*) { return reinterpret_cast<MaaTasker*>(&g_u6_maa.tasker); }
MaaRecoId MAA_CALL u6_rc(MaaContext*, const char*, const char*, const MaaImageBuffer*) { return 0; }
MaaController* MAA_CALL u6_gc(const MaaTasker*) { return reinterpret_cast<MaaController*>(&g_u6_maa.ctrl); }
MaaResource* MAA_CALL u6_gr(const MaaTasker*) { return nullptr; }
MaaBool MAA_CALL u6_gd(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*,
                       MaaBool*, MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) { return 0; }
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
    auto restore_logger = make_scope_guard([]() { Logger::instance().clear_sink(); });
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
