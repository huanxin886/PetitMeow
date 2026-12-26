#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/json_lite.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/model_metrics.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/probe_runner.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "tasks/lifecycle/recovery_in_place.hpp"
#include "tasks/routine/album_sync_internal.hpp"
#include "tasks/task_internal.hpp"
#include "test_framework.hpp"

namespace {

using namespace petit;
using namespace petit::common;

// ---- 1. CONFIG_ACK 字符串 / 数组 / 嵌套对象递归脱敏 ----

PETIT_TEST(ConfigAckRedactsStringsArraysAndNestedObjectsRecursively) {
    // 覆盖大小写不敏感敏感键、数组形态兑换码、空元素保留与嵌套对象子键。
    const std::string param = R"({
        "_petit_stamp": {
            "schemaVersion": 2,
            "sessionId": "sess-u1",
            "taskInstanceId": "inst-u1",
            "taskName": "PetitRedeemCodes",
            "action": "PetitRedeemCodes",
            "sequence": 3,
            "configHash": "cfg-u1"
        },
        "use_star_code": true,
        "error_code": "ERR_SAFE_CODE",
        "visit_mode": "star_code",
        "STAR_CODE": "STAR1234",
        "Visit_Star_Code": "VISIT567",
        "custom_codes": ["CODE_ALPHA", "", "CODE_BETA"],
        "Online_Codes": ["ONL_001", 987654, null],
        "skip_codes": [["NESTED_SKIP_1", "NESTED_SKIP_2"]],
        "access_token": "tok_plain_999",
        "client_secret": "sec_plain_888",
        "session_cookie": "sid=cookie_plain_777",
        "userPassword": "pwd_plain_666",
        "openai_api_key": "sk-proj-1234567890abcdef1234567890",
        "gift_cdk": "CDK_PLAIN_555",
        "my_redeem_code": "RDM_PLAIN_444",
        "nested": {
            "apiKey": "nested_apikey_333",
            "custom_codes": ["INNER_CODE_1", "INNER_CODE_2"],
            "safe_label": "plain_visible",
            "arr_of_objs": [
                {"user_token": "arr_obj_tok_222", "count": 2}
            ]
        },
        "secret_bundle": {
            "a": "bundle_val_111",
            "b": ["bundle_arr_000", ""],
            "c": ""
        }
    })";

    const auto v2 = evaluate_generic_config_ack_v2("PetitRedeemCodes", param);
    EXPECT_TRUE(v2.has_stamp);
    EXPECT_TRUE(v2.accepted);

    const std::vector<std::string> forbidden_plaintexts = {
        "STAR1234",
        "VISIT567",
        "CODE_ALPHA",
        "CODE_BETA",
        "ONL_001",
        "987654",
        "NESTED_SKIP_1",
        "NESTED_SKIP_2",
        "tok_plain_999",
        "sec_plain_888",
        "cookie_plain_777",
        "pwd_plain_666",
        "sk-proj-1234567890abcdef1234567890",
        "CDK_PLAIN_555",
        "RDM_PLAIN_444",
        "nested_apikey_333",
        "INNER_CODE_1",
        "INNER_CODE_2",
        "arr_obj_tok_222",
        "bundle_val_111",
        "bundle_arr_000",
    };
    for (const auto& secret : forbidden_plaintexts) {
        EXPECT_TRUE(v2.ack_line.find(secret) == std::string::npos);
    }

    EXPECT_TRUE(starts_with(v2.ack_line, kPrefixConfigAck));
    const auto parsed = parse_json(v2.ack_line.substr(kPrefixConfigAck.size()));
    EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
    const JsonValue* actual = parsed.value.find("actualValues");
    EXPECT_TRUE(actual != nullptr && actual->is_object());

    // 非敏感键绝不误伤。
    EXPECT_TRUE(actual->find("use_star_code") != nullptr && actual->find("use_star_code")->as_bool(false));
    EXPECT_EQ(actual->find("error_code")->as_string(), "ERR_SAFE_CODE");
    EXPECT_EQ(actual->find("visit_mode")->as_string(), "star_code");

    // 校验数组逐项脱敏（空串/null 保留，非空全部为 [REDACTED_SECRET]）。
    const JsonValue* custom_arr = actual->find("custom_codes");
    EXPECT_TRUE(custom_arr != nullptr && custom_arr->is_array() && custom_arr->as_array().size() == 3u);
    EXPECT_EQ(custom_arr->as_array()[0].as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(custom_arr->as_array()[1].as_string(), "");
    EXPECT_EQ(custom_arr->as_array()[2].as_string(), std::string(kRedactedSecret));

    const JsonValue* online_arr = actual->find("Online_Codes");
    EXPECT_TRUE(online_arr != nullptr && online_arr->is_array() && online_arr->as_array().size() == 3u);
    EXPECT_EQ(online_arr->as_array()[0].as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(online_arr->as_array()[1].as_string(), std::string(kRedactedSecret));
    EXPECT_TRUE(online_arr->as_array()[2].is_null());

    // 校验嵌套对象递归清洗与非敏感子键保留。
    const JsonValue* nested = actual->find("nested");
    EXPECT_TRUE(nested != nullptr && nested->is_object());
    EXPECT_EQ(nested->find("apiKey")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(nested->find("safe_label")->as_string(), "plain_visible");
    EXPECT_EQ(nested->find("custom_codes")->as_array()[0].as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(nested->find("arr_of_objs")->as_array()[0].find("user_token")->as_string(),
              std::string(kRedactedSecret));
    EXPECT_EQ(nested->find("arr_of_objs")->as_array()[0].find("count")->as_int(0), 2);

    const JsonValue* bundle = actual->find("secret_bundle");
    EXPECT_TRUE(bundle != nullptr && bundle->is_object());
    EXPECT_EQ(bundle->find("a")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(bundle->find("b")->as_array()[0].as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(bundle->find("b")->as_array()[1].as_string(), "");
    EXPECT_EQ(bundle->find("c")->as_string(), "");

    // v1 format_pi_config_ack_line 同样复用递归清洗，appliedSummary 零明文泄漏。
    const auto v1 = format_pi_config_ack_line("PetitRedeemCodes", param);
    EXPECT_TRUE(v1.has_value());
    for (const auto& secret : forbidden_plaintexts) {
        EXPECT_TRUE(v1->find(secret) == std::string::npos);
    }

    // 端到端真实 semanticHash 校验（含数组 custom_codes、大小写 STAR_CODE、敏感数字/布尔、LLM token 计数字段保留）。
    JsonValue expected_sem = JsonValue::object();
    expected_sem.set("STAR_CODE", std::string(kRedactedSecret));
    expected_sem.set("action", "PetitRedeemCodes");
    expected_sem.set("completion_tokens", 20);
    expected_sem.set("custom_codes", JsonValue(JsonValue::Array{JsonValue(std::string(kRedactedSecret)), JsonValue("")}));
    expected_sem.set("max_tokens", 512);
    JsonValue expected_nested = JsonValue::object();
    expected_nested.set("api_key", std::string(kRedactedSecret));
    expected_nested.set("safe", 1);
    expected_sem.set("nested", std::move(expected_nested));
    expected_sem.set("prompt_tokens", 10);
    expected_sem.set("schema_version", 2);
    expected_sem.set("secret_flag", std::string(kRedactedSecret));
    expected_sem.set("secret_num", std::string(kRedactedSecret));
    expected_sem.set("total_tokens", 128);
    const std::string expected_hash = petit::common::sha256_hex_lower(expected_sem.dump());

    const std::string parity_param = std::string(R"({
        "_petit_stamp": {
            "schemaVersion": 2,
            "sessionId": "sess-parity",
            "taskInstanceId": "inst-parity",
            "taskName": "PetitRedeemCodes",
            "action": "PetitRedeemCodes",
            "sequence": 7,
            "configHash": "cfg-parity",
            "semanticHash": ")") + expected_hash + R"("
        },
        "custom_codes": ["XBGD1234", ""],
        "STAR_CODE": "STAR9999",
        "nested": {"api_key": "sk-parity-secret", "safe": 1},
        "secret_num": 42,
        "secret_flag": true,
        "prompt_tokens": 10,
        "completion_tokens": 20,
        "total_tokens": 128,
        "max_tokens": 512
    })";
    const auto parity_ack = evaluate_generic_config_ack_v2("PetitRedeemCodes", parity_param);
    EXPECT_TRUE(parity_ack.has_stamp);
    EXPECT_TRUE(parity_ack.accepted);
    EXPECT_EQ(parity_ack.semantic_hash, expected_hash);
    EXPECT_TRUE(parity_ack.ack_line.find("XBGD1234") == std::string::npos);
    EXPECT_TRUE(parity_ack.ack_line.find("STAR9999") == std::string::npos);
    EXPECT_TRUE(parity_ack.ack_line.find("\"total_tokens\":128") != std::string::npos);
    EXPECT_FALSE(is_sensitive_telemetry_key("prompt_tokens"));
    EXPECT_FALSE(is_sensitive_telemetry_key("completion_tokens"));
    EXPECT_FALSE(is_sensitive_telemetry_key("total_tokens"));
    EXPECT_FALSE(is_sensitive_telemetry_key("max_tokens"));

    // 深度 >= 64（kMaxTelemetrySanitizeDepth）一律保守返回 [REDACTED_DEPTH_LIMIT] 防深层绕过。
    JsonValue deep_non_sensitive = JsonValue("leaf_beyond_64");
    for (int d = 0; d < kMaxTelemetrySanitizeDepth + 2; ++d) {
        JsonValue wrap = JsonValue::object();
        wrap.set("n", std::move(deep_non_sensitive));
        deep_non_sensitive = std::move(wrap);
    }
    const std::string deep_dumped = sanitize_telemetry_json(deep_non_sensitive).dump();
    EXPECT_TRUE(deep_dumped.find("leaf_beyond_64") == std::string::npos);
    EXPECT_TRUE(deep_dumped.find(std::string(kRedactedDepthLimit)) != std::string::npos);
}

// ---- 2. ProtocolEmitter 级别前缀区分与轻量敏感清洗 ----

PETIT_TEST(ProtocolEmitterLevelPrefixesAndSensitiveScrubbing) {
    // 机器协议行与人类级别日志行严格语义分离。
    const std::vector<std::string_view> machine_lines = {
        "@@PETIT:TASK_RESULT@@ {}",
        "@@PETIT:METRIC@@ {}",
        "@@PETIT:SHOT@@ {}",
        "@@PETIT:GALLERY@@ /tmp/a.png",
        "@@PETIT:CONFIG_ACK@@ {}",
        "@@PETIT:RISK@@ payment",
    };
    for (const auto line : machine_lines) {
        EXPECT_TRUE(is_protocol_line(line));
        EXPECT_FALSE(is_level_log_line(line));
    }

    const std::vector<std::string_view> level_lines = {
        "@@PETIT:DEBUG@@ dbg",
        "@@PETIT:INFO@@ inf",
        "@@PETIT:OK@@ ok",
        "@@PETIT:WARN@@ wrn",
        "@@PETIT:ERR@@ err",
    };
    for (const auto line : level_lines) {
        EXPECT_FALSE(is_protocol_line(line));
        EXPECT_TRUE(is_level_log_line(line));
    }

    EXPECT_EQ(level_log_prefix("DEBUG"), kPrefixDebug);
    EXPECT_EQ(level_log_prefix("INFO"), kPrefixInfo);
    EXPECT_EQ(level_log_prefix("OK"), kPrefixOk);
    EXPECT_EQ(level_log_prefix("WARN"), kPrefixWarn);
    EXPECT_EQ(level_log_prefix("ERR"), kPrefixErr);
    EXPECT_EQ(level_log_prefix("UNKNOWN"), kPrefixInfo);
    EXPECT_EQ(level_log_prefix(LogLevel::Warn), kPrefixWarn);

    // TASK_RESULT.detail 与 METRIC 敏感键值清洗与幂等性验证。
    TaskResultPayload tr{};
    tr.action = "PetitRedeemCodes";
    tr.ok = false;
    tr.detail = "auth failed token=abc12345, api_key=\"my_key_999\" Authorization: Bearer eyJsecret00001 sk-1234567890abcdef1234";
    const std::string tr_json = format_task_result_json(tr);
    EXPECT_TRUE(tr_json.find("abc12345") == std::string::npos);
    EXPECT_TRUE(tr_json.find("my_key_999") == std::string::npos);
    EXPECT_TRUE(tr_json.find("eyJsecret00001") == std::string::npos);
    EXPECT_TRUE(tr_json.find("sk-1234567890abcdef1234") == std::string::npos);
    EXPECT_TRUE(tr_json.find(std::string(kRedactedSecret)) != std::string::npos);

    const std::string scrubbed_once = ProtocolEmitter::sanitize_text(tr.detail);
    const std::string scrubbed_twice = ProtocolEmitter::sanitize_text(scrubbed_once);
    EXPECT_EQ(scrubbed_once, scrubbed_twice);

    // 非敏感值中的 star_code 不误伤，URL 查询串敏感参数止于 '&' 不吞后续字段。
    EXPECT_EQ(ProtocolEmitter::sanitize_text(R"({"visit_mode":"star_code","error_code":"ERR_1"})"),
              R"({"visit_mode":"star_code","error_code":"ERR_1"})");
    EXPECT_EQ(ProtocolEmitter::sanitize_text("https://host/cb?access_token=mysecret123&foo=bar"),
              "https://host/cb?access_token=[REDACTED_SECRET]&foo=bar");

    // 数组防整组放行与括号提前截断绕过回归（混合已脱敏+明文、值含 ']'、嵌套数组、未闭合数组）。
    const std::string mixed_arr = ProtocolEmitter::sanitize_text(
        R"(custom_codes=["[REDACTED_SECRET]", "REAL_CDK_999"])");
    EXPECT_TRUE(mixed_arr.find("REAL_CDK_999") == std::string::npos);
    EXPECT_EQ(mixed_arr, R"(custom_codes=["[REDACTED_SECRET]","[REDACTED_SECRET]"])");
    EXPECT_EQ(ProtocolEmitter::sanitize_text(mixed_arr), mixed_arr);

    const std::string unquoted_mixed = ProtocolEmitter::sanitize_text(
        "custom_codes=[[REDACTED_SECRET], REAL_CDK_999]");
    EXPECT_TRUE(unquoted_mixed.find("REAL_CDK_999") == std::string::npos);
    EXPECT_EQ(unquoted_mixed, "custom_codes=[[REDACTED_SECRET],[REDACTED_SECRET]]");
    EXPECT_EQ(ProtocolEmitter::sanitize_text(unquoted_mixed), unquoted_mixed);

    const std::string bracket_in_val = ProtocolEmitter::sanitize_text(
        R"(custom_codes=["foo]bar", "REAL_AFTER_BRACKET"])");
    EXPECT_TRUE(bracket_in_val.find("foo]bar") == std::string::npos);
    EXPECT_TRUE(bracket_in_val.find("REAL_AFTER_BRACKET") == std::string::npos);

    const std::string nested_arr = ProtocolEmitter::sanitize_text(
        R"(custom_codes=[["A"], ["REAL_SECRET"]])");
    EXPECT_TRUE(nested_arr.find("REAL_SECRET") == std::string::npos);
    EXPECT_EQ(nested_arr, R"(custom_codes=[["[REDACTED_SECRET]"],["[REDACTED_SECRET]"]])");

    const std::string unclosed_arr = ProtocolEmitter::sanitize_text(R"(custom_codes=["LEAK_UNCLOSED)");
    EXPECT_TRUE(unclosed_arr.find("LEAK_UNCLOSED") == std::string::npos);

    // 3 处文本漏网回归：bearer\t、内嵌转义 JSON `\"token\":\"secret\"`、大小写 SK-<16+>。
    EXPECT_EQ(ProtocolEmitter::sanitize_text("Authorization: Bearer\tabcdef123456"),
              "Authorization: Bearer\t[REDACTED_SECRET]");
    const std::string escaped_json = ProtocolEmitter::sanitize_text(
        R"({\"token\":\"escaped_secret_1\",\"secret\":\"a\\\"b_leak\",\"custom_codes\":[\"ESC_CDK_1\",\"\"]})");
    EXPECT_TRUE(escaped_json.find("escaped_secret_1") == std::string::npos);
    EXPECT_TRUE(escaped_json.find("b_leak") == std::string::npos);
    EXPECT_TRUE(escaped_json.find("ESC_CDK_1") == std::string::npos);
    EXPECT_EQ(ProtocolEmitter::sanitize_text(escaped_json), escaped_json);

    EXPECT_EQ(ProtocolEmitter::sanitize_text("key=SK-1234567890ABCDEF"), "key=[REDACTED_SECRET]");
    EXPECT_EQ(ProtocolEmitter::sanitize_text("short=SK-12345"), "short=SK-12345");

    std::vector<std::string> emitted;
    TaskContext ctx{};
    ctx.log = [&](std::string_view line) { emitted.emplace_back(line); };

    JsonValue metric = JsonValue::object();
    metric.set("phase", "redeem_test");
    metric.set("custom_codes", JsonValue(JsonValue::Array{JsonValue("RAW_CDK_1"), JsonValue("RAW_CDK_2")}));
    metric.set("detail", "cookie=sess_secret_xyz");
    ctx.emit_metric_json(metric);
    ctx.emit_metric(R"({"phase":"raw_metric","password":"raw_pwd_123","custom_codes":["RAW_ARR_1"]})");
    ctx.emit_risk("auth", "star_code=XY98ZT76");

    EXPECT_EQ(emitted.size(), std::size_t{3});
    for (const auto& line : emitted) {
        EXPECT_TRUE(is_protocol_line(line));
        EXPECT_TRUE(line.find("RAW_CDK_1") == std::string::npos);
        EXPECT_TRUE(line.find("RAW_CDK_2") == std::string::npos);
        EXPECT_TRUE(line.find("sess_secret_xyz") == std::string::npos);
        EXPECT_TRUE(line.find("raw_pwd_123") == std::string::npos);
        EXPECT_TRUE(line.find("RAW_ARR_1") == std::string::npos);
        EXPECT_TRUE(line.find("XY98ZT76") == std::string::npos);
    }
}

// ---- 3. ScopedLogContext 嵌套栈、固定深度 16 防护与线程隔离 ----

PETIT_TEST(ScopedLogContextNestingDepthLimitAndThreadIsolation) {
    // 编译期强制拒绝右值 std::string&&，从根源阻断悬空 string_view。
    static_assert(!std::is_constructible_v<ScopedLogStage, std::string&&>);
    static_assert(!std::is_constructible_v<ScopedLogStage, const std::string&&>);
    static_assert(!std::is_constructible_v<ScopedLogContext, std::string&&, std::string_view>);
    static_assert(!std::is_constructible_v<ScopedLogContext, std::string_view, std::string&&>);
    static_assert(!std::is_constructible_v<ScopedLogContext, std::string_view, std::string_view, std::string&&>);
    static_assert(std::is_constructible_v<ScopedLogStage, const char*>);
    static_assert(std::is_constructible_v<ScopedLogStage, const std::string&>);
    static_assert(std::is_constructible_v<ScopedLogStage, std::string_view>);

    EXPECT_EQ(current_log_context_depth(), std::size_t{0});
    EXPECT_TRUE(current_log_context().empty());
    EXPECT_EQ(current_log_context().round_index, -1);
    EXPECT_TRUE(current_log_context().op_stage.empty());

    {
        const ScopedLogContext outer("exec-1", "PetitFixedFishing", "inst-1", 1);
        EXPECT_TRUE(outer.active());
        EXPECT_EQ(current_log_context_depth(), std::size_t{1});
        EXPECT_EQ(current_log_context().execution_id, "exec-1");
        EXPECT_EQ(current_log_context().task_name, "PetitFixedFishing");
        EXPECT_EQ(current_log_context().task_instance_id, "inst-1");
        EXPECT_EQ(current_log_context().task_attempt, 1);
        EXPECT_EQ(current_log_context().round_index, -1);

        {
            const ScopedLogRound round_guard(5);
            EXPECT_EQ(current_log_context_depth(), std::size_t{2});
            EXPECT_EQ(current_log_context().execution_id, "exec-1");
            EXPECT_EQ(current_log_context().round_index, 5);
            {
                const ScopedLogStage stage_guard("wait_bite");
                EXPECT_EQ(current_log_context_depth(), std::size_t{3});
                EXPECT_EQ(current_log_context().task_name, "PetitFixedFishing");
                EXPECT_EQ(current_log_context().round_index, 5);
                EXPECT_EQ(current_log_context().op_stage, "wait_bite");

                // 线程隔离校验：子线程独立栈应从 0 开始，不干扰主线程。
                std::string worker_seen_exec;
                std::size_t worker_initial_depth = 99;
                std::thread t([&]() {
                    worker_initial_depth = current_log_context_depth();
                    const ScopedLogContext w("exec-worker", "WorkerTask", "inst-w", 3);
                    worker_seen_exec = std::string(current_log_context().execution_id);
                });
                t.join();
                EXPECT_EQ(worker_initial_depth, std::size_t{0});
                EXPECT_EQ(worker_seen_exec, "exec-worker");
                EXPECT_EQ(current_log_context().execution_id, "exec-1");
                EXPECT_EQ(current_log_context().op_stage, "wait_bite");
            }
            EXPECT_EQ(current_log_context_depth(), std::size_t{2});
            EXPECT_TRUE(current_log_context().op_stage.empty());
            EXPECT_EQ(current_log_context().round_index, 5);
        }
        EXPECT_EQ(current_log_context_depth(), std::size_t{1});
        EXPECT_EQ(current_log_context().round_index, -1);
    }
    EXPECT_EQ(current_log_context_depth(), std::size_t{0});

    // 超出固定深度 16 时优雅降级（不越界、不破坏栈顶，退出后完整回退至 0）。
    auto recurse_depth = [](auto&& self, int level, int& active_count, int& inactive_count) -> void {
        const ScopedLogRound g(level);
        if (g.active()) {
            ++active_count;
            EXPECT_EQ(current_log_context().round_index, level);
        } else {
            ++inactive_count;
            EXPECT_EQ(current_log_context_depth(), kMaxLogContextDepth);
            EXPECT_EQ(current_log_context().round_index, static_cast<int>(kMaxLogContextDepth) - 1);
        }
        if (level + 1 < 20) {
            self(self, level + 1, active_count, inactive_count);
        }
    };
    int active_cnt = 0;
    int inactive_cnt = 0;
    recurse_depth(recurse_depth, 0, active_cnt, inactive_cnt);
    EXPECT_EQ(active_cnt, static_cast<int>(kMaxLogContextDepth));
    EXPECT_EQ(inactive_cnt, 4);
    EXPECT_EQ(current_log_context_depth(), std::size_t{0});
}

// ---- 4. album_sync_catalog / recovery_in_place / ModelMetrics 统一协议 JSON 格式 ----

PETIT_TEST(UnifiedMetricEmittersProduceValidJsonLines) {
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    // 4 处 album_sync_catalog 指标均走统一 ProtocolEmitter。
    album_sync_detail::emit_album_skipped(ctx, "fish", 12);
    album_sync_detail::emit_album_progress(ctx, "fish", 2, {"鲤鱼", "草鱼"});
    album_sync_detail::emit_album_category_done(ctx, "生物", "水生生物", 10, 20, {"鲤鱼"}, true);
    album_sync_detail::emit_album_done(ctx, {"鲤鱼"}, {"fish"}, {"insect"}, {}, false);
    EXPECT_EQ(logs.size(), std::size_t{4});

    const std::vector<std::string> expected_phases = {
        "album_sync_skipped",
        "album_sync_progress",
        "album_sync_category_done",
        "album_sync_done",
    };
    for (std::size_t i = 0; i < logs.size(); ++i) {
        EXPECT_TRUE(starts_with(logs[i], kPrefixMetric));
        const auto p = parse_json(logs[i].substr(kPrefixMetric.size()));
        EXPECT_TRUE(p.ok() && p.value.is_object());
        EXPECT_EQ(p.value.find("phase")->as_string(), expected_phases[i]);
    }

    // recovery_in_place 使用 JsonValue::object() + ctx.emit_metric_json。
    logs.clear();
    const auto rec_res = run_auto_recovery(ctx, R"({"flow":"invalid_mode"})");
    EXPECT_FALSE(rec_res.ok);
    EXPECT_TRUE(rec_res.precheck_failed);
    std::string recovery_metric_json;
    for (const auto& l : logs) {
        if (starts_with(l, kPrefixMetric)) {
            recovery_metric_json = l.substr(kPrefixMetric.size());
        }
    }
    EXPECT_FALSE(recovery_metric_json.empty());
    const auto rp = parse_json(recovery_metric_json);
    EXPECT_TRUE(rp.ok() && rp.value.is_object());
    EXPECT_EQ(rp.value.find("type")->as_string(), "auto_recovery");
    EXPECT_EQ(rp.value.find("mode")->as_string(), "visit_return_move");
    EXPECT_TRUE(rp.value.find("precheck_failed")->as_bool(false));
    EXPECT_FALSE(rp.value.find("escaped")->as_bool(true));
    EXPECT_EQ(rp.value.find("steps_executed")->as_int(-1), 0);

    // ModelMetricsRegistry::format_metric_line 复用 ProtocolEmitter::format_metric_json。
    ModelTimingSummary summary{};
    summary.task = "PetitFixedFishing";
    summary.action = "PetitFixedFishing";
    summary.model = "fish_det";
    summary.calls = 4;
    summary.avg_ms = 12.345;
    const std::string model_line = ModelMetricsRegistry::format_metric_line(summary);
    EXPECT_TRUE(starts_with(model_line, kPrefixMetric));
    const auto mp = parse_json(model_line.substr(kPrefixMetric.size()));
    EXPECT_TRUE(mp.ok() && mp.value.is_object());
    EXPECT_EQ(mp.value.find("event")->as_string(), "model_inference_summary");
    EXPECT_EQ(mp.value.find("model")->as_string(), "fish_det");
}

// ---- 5. common::Logger 限流与 --probe stdout JSON 零污染 ----

PETIT_TEST(CommonLoggerRateLimitAndProbeStdoutIsolation) {
    struct Captured {
        LogLevel level;
        std::string tag;
        std::string msg;
        bool to_stderr;
    };
    std::vector<Captured> captured;
    auto& logger = Logger::instance();
    logger.reset_rate_limiter_for_tests();
    logger.set_sink([&](LogLevel lv, std::string_view tag, std::string_view msg, bool to_stderr) {
        captured.push_back(Captured{lv, std::string(tag), std::string(msg), to_stderr});
    });
    auto restore_logger = make_scope_guard([&]() { logger.clear_sink(); });

    EXPECT_TRUE(logger.log_rate_limited(LogLevel::Warn, "petit-probe", "fish_det",
                                        ErrorCode::ModelInferFailed, "ort failed", 10.0, true));
    EXPECT_FALSE(logger.log_rate_limited(LogLevel::Warn, "petit-probe", "fish_det",
                                         ErrorCode::ModelInferFailed, "ort failed", 11.5, true));
    EXPECT_TRUE(logger.log_rate_limited(LogLevel::Warn, "petit-probe", "fish_det",
                                        ErrorCode::ModelInferFailed, "ort failed", 15.5, true));
    EXPECT_EQ(captured.size(), std::size_t{2});
    EXPECT_TRUE(captured[0].to_stderr);
    EXPECT_TRUE(captured[1].msg.find("repeat_count=2") != std::string::npos);

    // --probe inspect_coastal_ai 走 Logger 写 stderr 诊断，同时 out 流严格输出单行合法 JSON。
    captured.clear();
    std::istringstream in(R"({"op":"inspect_coastal_ai","use_onnx":false})");
    std::ostringstream out;
    char arg0[] = "petit_probe";
    char arg1[] = "--probe";
    char arg2[] = "-";
    char* argv[] = {arg0, arg1, arg2};
    const int rc = run_probe_cli(3, argv, in, out);
    EXPECT_EQ(rc, kProbeExitOk);
    const std::string out_str = out.str();
    EXPECT_FALSE(out_str.empty());
    const auto parsed = parse_json(out_str);
    EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
    EXPECT_TRUE(parsed.value.find("ok") != nullptr && parsed.value.find("ok")->as_bool(false));
    bool saw_probe_diag = false;
    for (const auto& c : captured) {
        if (c.tag == "petit-probe" && c.to_stderr && c.msg.find("CoastalAiBundle:") != std::string::npos) {
            saw_probe_diag = true;
        }
    }
    EXPECT_TRUE(saw_probe_diag);

    // ModelDiagnostics 未绑定 emitter 时回落至 common::Logger (tag="petit-onnx", to_stderr=true) 并保留 5s 聚合计数。
    captured.clear();
    logger.reset_rate_limiter_for_tests();
    auto& diag = perception::onnx::ModelDiagnostics::instance();
    diag.clear_emitter();
    diag.reset_rate_limiter_for_tests();
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "ort_offline_err", 100.0);
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "ort_offline_err", 101.0);
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "ort_offline_err", 102.0);
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "ort_offline_err", 106.0);
    EXPECT_EQ(captured.size(), std::size_t{2});
    EXPECT_EQ(captured[0].tag, "petit-onnx");
    EXPECT_EQ(captured[0].level, LogLevel::Warn);
    EXPECT_TRUE(captured[0].to_stderr);
    EXPECT_TRUE(captured[0].msg.find("ort_offline_err") != std::string::npos);
    EXPECT_TRUE(captured[1].msg.find("repeat_count=3") != std::string::npos);

    // Logger::clear_sink() 并发排空在途回调（无 UAF）及自回调重入无死锁验证。
    std::atomic<bool> entered{false};
    std::atomic<bool> user_data_alive{true};
    std::atomic<bool> saw_alive_at_end{false};
    logger.set_sink([&](LogLevel, std::string_view, std::string_view, bool) {
        entered.store(true, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        saw_alive_at_end.store(user_data_alive.load(std::memory_order_acquire), std::memory_order_release);
    });
    std::thread log_worker([&]() { logger.diag("drain-test", "in_flight_msg", true); });
    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    logger.clear_sink();
    user_data_alive.store(false, std::memory_order_release);
    log_worker.join();
    EXPECT_TRUE(saw_alive_at_end.load(std::memory_order_acquire));

    // 自回调重入调用 clear_sink() 必须立即返回而不死锁。
    bool reentrant_ok = false;
    logger.set_sink([&](LogLevel, std::string_view, std::string_view, bool) {
        logger.clear_sink();
        reentrant_ok = true;
    });
    logger.diag("reentrant-test", "trigger", true);
    EXPECT_TRUE(reentrant_ok);
    EXPECT_FALSE(logger.has_sink());
}

// ---- 6. AgentRuntime 级别前缀路由与 run_guarded_action ScopedLogContext 自动压栈 ----

struct MockRuntimeMaaState {
    std::vector<std::uint8_t> frame_bgr;
    int fake_tasker = 1;
    int fake_ctrl = 2;
    int fake_ctx = 3;
};
MockRuntimeMaaState g_rt_maa;

MaaCtrlId MAA_CALL u1_ctrl_ok_4(MaaController*, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL u1_ctrl_ok_1(MaaController*, int32_t) { return 1; }
MaaCtrlId MAA_CALL u1_ctrl_swipe(MaaController*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t) { return 1; }
MaaCtrlId MAA_CALL u1_ctrl_str(MaaController*, const char*) { return 1; }
MaaCtrlId MAA_CALL u1_ctrl_sc(MaaController*) { return 1; }
MaaStatus MAA_CALL u1_ctrl_wait(const MaaController*, MaaCtrlId) { return MaaStatus_Succeeded; }
MaaBool MAA_CALL u1_ctrl_cached_img(const MaaController*, MaaImageBuffer*) { return g_rt_maa.frame_bgr.empty() ? 0 : 1; }
MaaBool MAA_CALL u1_ctrl_res(const MaaController*, int32_t* w, int32_t* h) {
    if (w) *w = 1280;
    if (h) *h = 720;
    return 1;
}
MaaBool MAA_CALL u1_ctrl_info(const MaaController*, MaaStringBuffer*) { return 0; }
MaaImageBuffer* MAA_CALL u1_img_create(void) { return reinterpret_cast<MaaImageBuffer*>(&g_rt_maa.frame_bgr); }
void MAA_CALL u1_img_destroy(MaaImageBuffer*) {}
MaaBool MAA_CALL u1_img_empty(const MaaImageBuffer*) { return g_rt_maa.frame_bgr.empty() ? 1 : 0; }
int32_t MAA_CALL u1_img_w(const MaaImageBuffer*) { return 16; }
int32_t MAA_CALL u1_img_h(const MaaImageBuffer*) { return 16; }
int32_t MAA_CALL u1_img_c(const MaaImageBuffer*) { return 3; }
void* MAA_CALL u1_img_raw(const MaaImageBuffer*) { return g_rt_maa.frame_bgr.empty() ? nullptr : g_rt_maa.frame_bgr.data(); }
MaaBool MAA_CALL u1_img_set_raw(MaaImageBuffer*, void*, int32_t, int32_t, int32_t) { return 1; }
MaaStringBuffer* MAA_CALL u1_str_create(void) { return reinterpret_cast<MaaStringBuffer*>(&g_rt_maa.fake_ctx); }
void MAA_CALL u1_str_destroy(MaaStringBuffer*) {}
MaaBool MAA_CALL u1_str_empty(const MaaStringBuffer*) { return 1; }
const char* MAA_CALL u1_str_get(const MaaStringBuffer*) { return ""; }
MaaSize MAA_CALL u1_str_size(const MaaStringBuffer*) { return 0; }
MaaTasker* MAA_CALL u1_ctx_tasker(const MaaContext*) { return reinterpret_cast<MaaTasker*>(&g_rt_maa.fake_tasker); }
MaaRecoId MAA_CALL u1_ctx_reco(MaaContext*, const char*, const char*, const MaaImageBuffer*) { return 0; }
MaaController* MAA_CALL u1_tasker_ctrl(const MaaTasker*) { return reinterpret_cast<MaaController*>(&g_rt_maa.fake_ctrl); }
MaaResource* MAA_CALL u1_tasker_res(const MaaTasker*) { return nullptr; }
MaaBool MAA_CALL u1_tasker_detail(const MaaTasker*, MaaRecoId, MaaStringBuffer*, MaaStringBuffer*,
                                  MaaBool*, MaaRect*, MaaStringBuffer*, MaaImageBuffer*, MaaImageListBuffer*) { return 0; }
MaaTaskId MAA_CALL u1_tasker_stop(MaaTasker*) { return 1; }
MaaBool MAA_CALL u1_tasker_stopping(const MaaTasker*) { return 0; }
MaaBool MAA_CALL u1_res_opt(MaaResource*, MaaResOption, MaaOptionValue, MaaOptionValueSize) { return 1; }

MaaApiTable make_u1_mock_api() {
    MaaApiTable t{};
    t.ControllerPostTouchDown = u1_ctrl_ok_4;
    t.ControllerPostTouchMove = u1_ctrl_ok_4;
    t.ControllerPostTouchUp = u1_ctrl_ok_1;
    t.ControllerPostSwipeV2 = u1_ctrl_swipe;
    t.ControllerPostClickKey = u1_ctrl_ok_1;
    t.ControllerPostInputText = u1_ctrl_str;
    t.ControllerPostStartApp = u1_ctrl_str;
    t.ControllerPostScreencap = u1_ctrl_sc;
    t.ControllerWait = u1_ctrl_wait;
    t.ControllerCachedImage = u1_ctrl_cached_img;
    t.ControllerGetResolution = u1_ctrl_res;
    t.ControllerGetInfo = u1_ctrl_info;
    t.ImageBufferCreate = u1_img_create;
    t.ImageBufferDestroy = u1_img_destroy;
    t.ImageBufferIsEmpty = u1_img_empty;
    t.ImageBufferWidth = u1_img_w;
    t.ImageBufferHeight = u1_img_h;
    t.ImageBufferChannels = u1_img_c;
    t.ImageBufferGetRawData = u1_img_raw;
    t.ImageBufferSetRawData = u1_img_set_raw;
    t.StringBufferCreate = u1_str_create;
    t.StringBufferDestroy = u1_str_destroy;
    t.StringBufferIsEmpty = u1_str_empty;
    t.StringBufferGet = u1_str_get;
    t.StringBufferSize = u1_str_size;
    t.ContextGetTasker = u1_ctx_tasker;
    t.ContextRunRecognitionDirect = u1_ctx_reco;
    t.ContextRunRecognition = u1_ctx_reco;
    t.TaskerGetController = u1_tasker_ctrl;
    t.TaskerGetResource = u1_tasker_res;
    t.TaskerGetRecognitionDetail = u1_tasker_detail;
    t.TaskerPostStop = u1_tasker_stop;
    t.TaskerStopping = u1_tasker_stopping;
    t.ResourceSetOption = u1_res_opt;
    return t;
}

PETIT_TEST(AgentRuntimeLogUserAndGuardedActionScopedLogContext) {
    const MaaApiTable api = make_u1_mock_api();
    g_rt_maa.frame_bgr.assign(16u * 16u * 3u, 60u);

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         ("petit_u1_runtime_" + std::to_string(stamp));
    std::filesystem::create_directories(tmp_dir);
    auto cleanup = make_scope_guard([&]() {
        std::error_code ec;
        std::filesystem::remove_all(tmp_dir, ec);
    });
    {
        std::ofstream ofs(tmp_dir / "active_task.json", std::ios::binary | std::ios::trunc);
        ofs << R"({"executionId":"exec-u1-rt","taskInstanceId":"inst-u1-rt","taskAttempt":2,"displayGeneration":9,"taskName":"DailyMail","entry":"PetitClaimMail","resultFile":"res_u1.json"})";
    }

    std::vector<std::string> captured;
    auto cb = [](const char* line, int, void* ud) {
        if (line && ud) {
            static_cast<std::vector<std::string>*>(ud)->emplace_back(line);
        }
    };

    agent_rt::AgentRuntime rt{};
    rt.api = &api;
    rt.log_sink = {cb, &captured};
    rt.result_dir = tmp_dir;

    // 校验 AgentRuntime::log_user 与 log_from_ctx 使用统一级别前缀常量且直传人类级别行同样清洗敏感串。
    rt.log_user("WARN", "token=secret_user_tok");
    rt.log_from_ctx("@@PETIT:ERR@@ already_formatted token=raw_err_tok");
    EXPECT_EQ(captured.size(), std::size_t{2});
    EXPECT_EQ(captured[0], "@@PETIT:WARN@@ token=[REDACTED_SECRET]");
    EXPECT_EQ(captured[1], "@@PETIT:ERR@@ already_formatted token=[REDACTED_SECRET]");

    // 校验 run_guarded_action 自动压入 ScopedLogContext 并在退出后恢复。
    auto* fake_ctx = reinterpret_cast<MaaContext*>(&g_rt_maa.fake_ctx);
    std::string seen_exec;
    std::string seen_task;
    std::string seen_inst;
    int seen_attempt = -1;
    std::size_t seen_depth = 0;

    const MaaBool ok = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitClaimMail", false,
        [&](TaskContext&, std::string_view) {
            const auto& snap = current_log_context();
            seen_exec = std::string(snap.execution_id);
            seen_task = std::string(snap.task_name);
            seen_inst = std::string(snap.task_instance_id);
            seen_attempt = snap.task_attempt;
            seen_depth = current_log_context_depth();
            return true;
        },
        true);
    EXPECT_EQ(ok, 1);
    EXPECT_EQ(seen_depth, std::size_t{1});
    EXPECT_EQ(seen_exec, "exec-u1-rt");
    EXPECT_EQ(seen_task, "DailyMail");
    EXPECT_EQ(seen_inst, "inst-u1-rt");
    EXPECT_EQ(seen_attempt, 2);
    EXPECT_EQ(current_log_context_depth(), std::size_t{0});

    // 校验异常退出同样可靠恢复 ScopedLogContext。
    const MaaBool exc_ok = agent_rt::run_guarded_action(
        fake_ctx, "{}", &rt, "PetitClaimMail", false,
        [](TaskContext&, std::string_view) -> bool {
            const ScopedLogStage st("boom_stage");
            EXPECT_EQ(current_log_context_depth(), std::size_t{2});
            throw std::runtime_error("intentional_u1_exception");
        },
        true);
    EXPECT_EQ(exc_ok, 0);
    EXPECT_EQ(current_log_context_depth(), std::size_t{0});

    // 校验 run_start_game_action 压栈并在退出后安全出栈。
    rt.stop_requested.store(true);
    (void)agent_rt::run_start_game_action(fake_ctx, R"({"probe_only":true})", &rt);
    rt.stop_requested.store(false);
    EXPECT_EQ(current_log_context_depth(), std::size_t{0});
}

// ---- 7. 7 键身份精确脱敏与含 uid 非敏感键白名单放行（与 Kotlin UnifiedRedactor 1:1 锁步） ----

PETIT_TEST(IdentityKeysExactRedactionAndSafeUidKeysAllowlist) {
    // 新增 7 个精确身份键（含大小写与 camelCase 变体）全部识别为敏感键。
    const std::vector<std::string_view> exact_sensitive = {
        "uid",
        "UID",
        "player_uid",
        "PLAYER_UID",
        "playeruid",
        "playerUid",
        "account_id",
        "ACCOUNT_ID",
        "accountid",
        "accountId",
        "user_id",
        "USER_ID",
        "userid",
        "userId",
    };
    for (const std::string_view k : exact_sensitive) {
        EXPECT_TRUE(is_sensitive_telemetry_key(k));
    }

    // 含 uid/account 子串但非敏感的键严禁误杀。
    const std::vector<std::string_view> safe_keys = {
        "radiant_screenshot_mask_uid",
        "miracle_feast_screenshot_mask_uid",
        "water_watch_during_guide_back",
        "max_guide_back_steps",
        "guide_modal",
        "bpp_uid",
        "uuid",
        "uid_hash",
        "account_hash",
    };
    for (const std::string_view k : safe_keys) {
        EXPECT_FALSE(is_sensitive_telemetry_key(k));
    }

    // 结构化 JSON 与 CONFIG_ACK v2 脱敏验证：7 键全脱敏，非敏感含 uid 键全放行。
    const std::string param = R"({
        "_petit_stamp": {
            "schemaVersion": 2,
            "sessionId": "sess-uid",
            "taskInstanceId": "inst-uid",
            "taskName": "PetitDaily",
            "action": "PetitDaily",
            "sequence": 1,
            "configHash": "cfg-uid"
        },
        "uid": "100200300",
        "player_uid": "200300400",
        "playerUid": 300400500,
        "account_id": "acc_secret_01",
        "accountId": "acc_secret_02",
        "user_id": "usr_secret_01",
        "userId": "usr_secret_02",
        "radiant_screenshot_mask_uid": true,
        "miracle_feast_screenshot_mask_uid": false,
        "guide_modal": "dismissed",
        "bpp_uid": "island_bpp_01",
        "uuid": "550e8400-e29b-41d4-a716-446655440000",
        "uid_hash": "a1b2c3d4",
        "account_hash": "deadbeef"
    })";
    const auto ack = evaluate_generic_config_ack_v2("PetitDaily", param);
    EXPECT_TRUE(ack.has_stamp);
    EXPECT_TRUE(ack.accepted);

    const std::vector<std::string> forbidden = {
        "100200300",
        "200300400",
        "300400500",
        "acc_secret_01",
        "acc_secret_02",
        "usr_secret_01",
        "usr_secret_02",
    };
    for (const auto& s : forbidden) {
        EXPECT_TRUE(ack.ack_line.find(s) == std::string::npos);
    }

    const auto parsed = parse_json(ack.ack_line.substr(kPrefixConfigAck.size()));
    EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
    const JsonValue* actual = parsed.value.find("actualValues");
    EXPECT_TRUE(actual != nullptr && actual->is_object());
    EXPECT_EQ(actual->find("uid")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(actual->find("player_uid")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(actual->find("playerUid")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(actual->find("account_id")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(actual->find("accountId")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(actual->find("user_id")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(actual->find("userId")->as_string(), std::string(kRedactedSecret));

    EXPECT_TRUE(actual->find("radiant_screenshot_mask_uid")->as_bool(false));
    EXPECT_FALSE(actual->find("miracle_feast_screenshot_mask_uid")->as_bool(true));
    EXPECT_EQ(actual->find("guide_modal")->as_string(), "dismissed");
    EXPECT_EQ(actual->find("bpp_uid")->as_string(), "island_bpp_01");
    EXPECT_EQ(actual->find("uuid")->as_string(), "550e8400-e29b-41d4-a716-446655440000");
    EXPECT_EQ(actual->find("uid_hash")->as_string(), "a1b2c3d4");
    EXPECT_EQ(actual->find("account_hash")->as_string(), "deadbeef");

    // 自由文本日志脱敏：7 精确键抹除，safe 键（uid_hash / bpp_uid / uuid / account_hash / guide_modal）原样保留。
    const std::string raw_text =
        "UID=12345678 player_uid=p111 playerUid=\"p222\" account_id:333333 accountId=a444 "
        "user_id=555555 userId=\"u666\" uid_hash=a1b2c3d4 account_hash=cafebabe bpp_uid=raw_bpp "
        "uuid=550e8400 guide_modal=ok radiant_screenshot_mask_uid=true";
    const std::string scrubbed = ProtocolEmitter::sanitize_text(raw_text);
    EXPECT_TRUE(scrubbed.find("12345678") == std::string::npos);
    EXPECT_TRUE(scrubbed.find("p111") == std::string::npos);
    EXPECT_TRUE(scrubbed.find("p222") == std::string::npos);
    EXPECT_TRUE(scrubbed.find("333333") == std::string::npos);
    EXPECT_TRUE(scrubbed.find("a444") == std::string::npos);
    EXPECT_TRUE(scrubbed.find("555555") == std::string::npos);
    EXPECT_TRUE(scrubbed.find("u666") == std::string::npos);
    EXPECT_TRUE(scrubbed.find("uid_hash=a1b2c3d4") != std::string::npos);
    EXPECT_TRUE(scrubbed.find("account_hash=cafebabe") != std::string::npos);
    EXPECT_TRUE(scrubbed.find("bpp_uid=raw_bpp") != std::string::npos);
    EXPECT_TRUE(scrubbed.find("uuid=550e8400") != std::string::npos);
    EXPECT_TRUE(scrubbed.find("guide_modal=ok") != std::string::npos);
    EXPECT_TRUE(scrubbed.find("radiant_screenshot_mask_uid=true") != std::string::npos);
    EXPECT_EQ(ProtocolEmitter::sanitize_text(scrubbed), scrubbed);
}

// ---- 8. ProtocolEmitter::format_shot 与 detail::emit_shot 脱敏、可选节流与 trace_id/span_id ----

PETIT_TEST(FormatShotAndDetailEmitShotRedactionThrottleAndTrace) {
    // 1. ProtocolEmitter::format_shot 对 JSON 与自由文本均执行敏感清洗并保留非敏感含 uid 键。
    const std::string shot_json_line = ProtocolEmitter::format_shot(
        R"({"event":"stuck","uid":"99887766","playerUid":"554433","account_id":"acc_1","userId":"u_1","token":"tok_1","uid_hash":"0f1e2d3c","bpp_uid":"bpp_ok"})");
    EXPECT_TRUE(starts_with(shot_json_line, kPrefixShot));
    EXPECT_TRUE(shot_json_line.find("99887766") == std::string::npos);
    EXPECT_TRUE(shot_json_line.find("554433") == std::string::npos);
    EXPECT_TRUE(shot_json_line.find("acc_1") == std::string::npos);
    EXPECT_TRUE(shot_json_line.find("u_1") == std::string::npos);
    EXPECT_TRUE(shot_json_line.find("tok_1") == std::string::npos);
    const auto shot_parsed = parse_json(shot_json_line.substr(kPrefixShot.size()));
    EXPECT_TRUE(shot_parsed.ok() && shot_parsed.value.is_object());
    EXPECT_EQ(shot_parsed.value.find("uid")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(shot_parsed.value.find("uid_hash")->as_string(), "0f1e2d3c");
    EXPECT_EQ(shot_parsed.value.find("bpp_uid")->as_string(), "bpp_ok");

    const std::string shot_text_line =
        ProtocolEmitter::format_shot("raw_shot uid=77665544 token=raw_tok uid_hash=1234abcd");
    EXPECT_TRUE(shot_text_line.find("77665544") == std::string::npos);
    EXPECT_TRUE(shot_text_line.find("raw_tok") == std::string::npos);
    EXPECT_TRUE(shot_text_line.find("uid_hash=1234abcd") != std::string::npos);

    // 2. detail::emit_shot：清洗 event/stage/tag/meta + 无隐藏全局节流 + 可选 throttle + trace_id/span_id。
    class U1ShotFakeClock final : public IClock {
    public:
        double now_val = 10.0;
        double now_s() const override { return now_val; }
        void sleep_s(double seconds) override { now_val += seconds; }
    };

    U1ShotFakeClock clock;
    std::vector<std::string> lines;
    TaskContext ctx{};
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) { lines.emplace_back(line); };

    JsonValue meta = JsonValue::object();
    meta.set("uid", "secret_uid_001");
    meta.set("accountId", "secret_acc_002");
    meta.set("uid_hash", "abcd1234");
    meta.set("guide_modal", true);

    // 未传 throttle 时同时间戳重复调用均放行（严禁隐藏 static 节流器），且无活跃 trace 时不新增 trace_id/span_id。
    petit::detail::emit_shot(ctx, "stuck", "stage uid=111222", "tag token=raw_tag_tok", &meta);
    petit::detail::emit_shot(ctx, "stuck", "stage uid=111222", "tag token=raw_tag_tok", &meta);
    EXPECT_EQ(lines.size(), std::size_t{2});
    EXPECT_TRUE(lines[0].find("secret_uid_001") == std::string::npos);
    EXPECT_TRUE(lines[0].find("secret_acc_002") == std::string::npos);
    EXPECT_TRUE(lines[0].find("111222") == std::string::npos);
    EXPECT_TRUE(lines[0].find("raw_tag_tok") == std::string::npos);

    const auto no_trace_p = parse_json(lines[0].substr(kPrefixShot.size()));
    EXPECT_TRUE(no_trace_p.ok() && no_trace_p.value.is_object());
    EXPECT_TRUE(no_trace_p.value.find("trace_id") == nullptr);
    EXPECT_TRUE(no_trace_p.value.find("span_id") == nullptr);
    EXPECT_EQ(no_trace_p.value.find("meta")->find("uid")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(no_trace_p.value.find("meta")->find("accountId")->as_string(), std::string(kRedactedSecret));
    EXPECT_EQ(no_trace_p.value.find("meta")->find("uid_hash")->as_string(), "abcd1234");
    EXPECT_TRUE(no_trace_p.value.find("meta")->find("guide_modal")->as_bool(false));

    // 显式传入 RuntimeShotThrottle 时按窗口限频，且支持别名为规范 kind 桶与自定义事件名。
    lines.clear();
    RuntimeShotThrottle throttle(5.0);
    petit::detail::emit_shot(ctx, "bite", "icon", "bite_tag", &meta, &throttle);
    clock.now_val = 12.0;
    petit::detail::emit_shot(ctx, "fishing", "ring", "bite_tag", &meta, &throttle); // 同桶限流
    petit::detail::emit_shot(ctx, "bite", "icon", "other_tag", &meta, &throttle);   // 不同 tag 放行
    clock.now_val = 15.5;
    petit::detail::emit_shot(ctx, "bite", "icon", "bite_tag", &meta, &throttle);    // 窗外放行
    EXPECT_EQ(lines.size(), std::size_t{3});

    // 活跃 ScopedLogContext 存在有效 hex trace_id/span_id 时自动挂载，退出后恢复不挂载。
    lines.clear();
    {
        const ScopedLogContext trace_guard(
            "exec-shot", "PetitFishing", "inst-shot", 1, -1, {},
            "0123456789ABCDEF0123456789abcdef", "89ABCDEF01234567");
        petit::detail::emit_shot(ctx, "cast", "released", "cast_released");
    }
    petit::detail::emit_shot(ctx, "cast", "released", "cast_released");
    EXPECT_EQ(lines.size(), std::size_t{2});

    const auto with_trace_p = parse_json(lines[0].substr(kPrefixShot.size()));
    EXPECT_TRUE(with_trace_p.ok() && with_trace_p.value.is_object());
    EXPECT_EQ(with_trace_p.value.find("trace_id")->as_string(), "0123456789abcdef0123456789abcdef");
    EXPECT_EQ(with_trace_p.value.find("span_id")->as_string(), "89abcdef01234567");

    const auto after_trace_p = parse_json(lines[1].substr(kPrefixShot.size()));
    EXPECT_TRUE(after_trace_p.ok() && after_trace_p.value.is_object());
    EXPECT_TRUE(after_trace_p.value.find("trace_id") == nullptr);
    EXPECT_TRUE(after_trace_p.value.find("span_id") == nullptr);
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
        }
    }
    if (failed > 0) {
        std::cerr << "[SUMMARY] test_u1_logging_redaction FAILED (" << passed << " passed, " << failed << " failed)\n";
        return 1;
    }
    std::cout << "[SUMMARY] test_u1_logging_redaction PASSED (" << passed << "/" << passed << ")\n";
    return 0;
}
