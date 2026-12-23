#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/clock.hpp"
#include "petit/common/runtime/log_context.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/json_lite.hpp"
#include "test_framework.hpp"

namespace {

using namespace petit;
using namespace petit::common;

struct FakeNsClock {
    std::int64_t current_ns = 1'000'000'000LL;

    void advance_ms(double ms) noexcept {
        current_ns += static_cast<std::int64_t>(std::llround(ms * 1'000'000.0));
    }

    static std::int64_t now_ns(void* ctx) noexcept {
        return static_cast<const FakeNsClock*>(ctx)->current_ns;
    }
};

struct FakeSimClock final : IClock {
    FakeNsClock* ns_clock = nullptr;
    double elapsed_s = 0.0;

    explicit FakeSimClock(FakeNsClock* clk) : ns_clock(clk) {}

    double now_s() const override { return elapsed_s; }

    void sleep_s(double seconds) override {
        if (seconds > 0.0) {
            // 模拟 SystemClock::sleep_s 单点埋点，验证 sleep_interruptible 不产生重叠 sleep_wait 桶。
            PETIT_OP_SPAN(OpCategory::SleepWait, "sleep");
            elapsed_s += seconds;
            if (ns_clock != nullptr) {
                ns_clock->advance_ms(seconds * 1000.0);
            }
        }
    }
};

struct MetricSink {
    std::vector<std::string> raw_lines;
    std::vector<JsonValue> events;

    ProtocolEmitter make_emitter() {
        return ProtocolEmitter([this](std::string_view line) {
            raw_lines.emplace_back(line);
            const std::string_view prefix = kPrefixMetric;
            if (line.size() > prefix.size() && line.substr(0, prefix.size()) == prefix) {
                auto parsed = parse_json(line.substr(prefix.size()));
                if (parsed.ok() && parsed.value.is_object()) {
                    events.push_back(std::move(parsed.value));
                }
            }
        });
    }

    std::vector<const JsonValue*> find_by_event(std::string_view event_name) const {
        std::vector<const JsonValue*> out;
        for (const auto& ev : events) {
            if (const auto* f = ev.find("event"); f && f->as_string() == event_name) {
                out.push_back(&ev);
            }
        }
        return out;
    }
};

void set_env_var(const char* name, const char* value) {
#if defined(_WIN32)
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value == nullptr || value[0] == '\0') {
        unsetenv(name);
    } else {
        setenv(name, value, 1);
    }
#endif
}

class ScopedEnvGuard {
public:
    explicit ScopedEnvGuard(const char* name) : name_(name) {
        if (const char* cur = std::getenv(name); cur != nullptr) {
            had_old_ = true;
            old_val_ = cur;
        }
    }

    ~ScopedEnvGuard() {
        if (had_old_) {
            set_env_var(name_.c_str(), old_val_.c_str());
        } else {
            set_env_var(name_.c_str(), nullptr);
        }
        OperationTracer::refresh_enabled_from_env();
    }

private:
    std::string name_;
    bool had_old_ = false;
    std::string old_val_;
};

const OpBucketSnapshot* find_bucket(const TaskTimingSnapshot& snap,
                                    OpCategory cat,
                                    std::string_view tag) {
    for (const auto& b : snap.ops) {
        if (b.category == cat && b.tag == tag) {
            return &b;
        }
    }
    return nullptr;
}

const JsonValue* find_op_json(const JsonValue& ops_arr,
                              std::string_view cat,
                              std::string_view tag) {
    if (!ops_arr.is_array()) return nullptr;
    for (const auto& item : ops_arr.as_array()) {
        const auto* c = item.find("cat");
        const auto* t = item.find("tag");
        if (c && t && c->as_string() == cat && t->as_string() == tag) {
            return &item;
        }
    }
    return nullptr;
}

// ---- 1. 18 类 OpCategory 枚举名与跨端协议 1:1 对齐 ----

PETIT_TEST(CategoryNamesMatchCrossPlatformContract) {
    constexpr std::array<std::pair<OpCategory, std::string_view>, kOpCategoryCount> kExpected = {{
        {OpCategory::Round, "round"},
        {OpCategory::Capture, "capture"},
        {OpCategory::Inference, "inference"},
        {OpCategory::ModelLoad, "model_load"},
        {OpCategory::Ocr, "ocr"},
        {OpCategory::Navigation, "navigation"},
        {OpCategory::CameraTurn, "camera_turn"},
        {OpCategory::JoystickMove, "joystick_move"},
        {OpCategory::Touch, "touch"},
        {OpCategory::GuardOverlay, "guard_overlay"},
        {OpCategory::GuardNetwork, "guard_network"},
        {OpCategory::Dialogue, "dialogue"},
        {OpCategory::AutoEat, "auto_eat"},
        {OpCategory::ToolSwitch, "tool_switch"},
        {OpCategory::PhoneMenu, "phone_menu"},
        {OpCategory::SleepWait, "sleep_wait"},
        {OpCategory::Action, "action"},
        {OpCategory::Other, "other"},
    }};

    EXPECT_EQ(kOpCategoryCount, 18u);
    for (const auto& [cat, name] : kExpected) {
        EXPECT_EQ(op_category_name(cat), name);
    }
    EXPECT_EQ(op_category_name(OpCategory::Count), std::string_view("other"));
}

// ---- 2. inclusive_ms vs exclusive_ms 精确数学验证 + 错误/推理元数据 ----

PETIT_TEST(InclusiveVsExclusiveNestedMathExact) {
    FakeNsClock clk;
    MetricSink sink;
    OperationTracer tracer("PetitFixedFishing", "PetitFixedFishing", "fishing",
                           sink.make_emitter(), &FakeNsClock::now_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);

    {
        ScopedOpSpan outer(OpCategory::Action, "outer");
        clk.advance_ms(12.0);
        {
            ScopedOpSpan cap(OpCategory::Capture, "frame");
            clk.advance_ms(30.0);
        }
        clk.advance_ms(8.0);
        {
            ScopedOpSpan inf(OpCategory::Inference, "fish_det");
            inf.set_inference_meta("XNNPACK", true);
            clk.advance_ms(40.0);
            {
                ScopedOpSpan wait(OpCategory::SleepWait, "sleep");
                clk.advance_ms(10.0);
                wait.mark_error();
            }
        }
    }

    const TaskTimingSnapshot snap = tracer.snapshot_task_timing();
    const auto* b_outer = find_bucket(snap, OpCategory::Action, "outer");
    const auto* b_cap = find_bucket(snap, OpCategory::Capture, "frame");
    const auto* b_inf = find_bucket(snap, OpCategory::Inference, "fish_det");
    const auto* b_wait = find_bucket(snap, OpCategory::SleepWait, "sleep");

    EXPECT_TRUE(b_outer != nullptr);
    EXPECT_TRUE(b_cap != nullptr);
    EXPECT_TRUE(b_inf != nullptr);
    EXPECT_TRUE(b_wait != nullptr);

    // outer incl = 12 + 30 + 8 + 40 + 10 = 100ms, excl = 100 - 30 - 50 = 20ms
    EXPECT_NEAR(b_outer->total_ms, 100.0, 1e-3);
    EXPECT_NEAR(b_outer->excl_ms, 20.0, 1e-3);
    EXPECT_EQ(b_outer->errors, 0u);

    // frame incl = 30ms, excl = 30ms
    EXPECT_NEAR(b_cap->total_ms, 30.0, 1e-3);
    EXPECT_NEAR(b_cap->excl_ms, 30.0, 1e-3);

    // fish_det incl = 50ms, excl = 50 - 10 = 40ms, cold = 1, ep = XNNPACK
    EXPECT_NEAR(b_inf->total_ms, 50.0, 1e-3);
    EXPECT_NEAR(b_inf->excl_ms, 40.0, 1e-3);
    EXPECT_EQ(b_inf->cold_calls, 1u);
    EXPECT_EQ(b_inf->ep, std::string("XNNPACK"));

    // sleep incl = 10ms, excl = 10ms, err = 1
    EXPECT_NEAR(b_wait->total_ms, 10.0, 1e-3);
    EXPECT_NEAR(b_wait->excl_ms, 10.0, 1e-3);
    EXPECT_EQ(b_wait->errors, 1u);

    // 守恒性质：全树所有互斥耗时之和 == 根节点总耗时（零重复扣除）。
    const double sum_excl = b_outer->excl_ms + b_cap->excl_ms + b_inf->excl_ms + b_wait->excl_ms;
    EXPECT_NEAR(sum_excl, 100.0, 1e-3);
}

// ---- 3. 32 层深嵌套防溢出 ----

static void recurse_spans(FakeNsClock& clk, int depth, int max_depth) {
    if (depth >= max_depth) return;
    // 前 32 层使用同一 tag 测试嵌套栈容量与净耗时核算。
    ScopedOpSpan span(OpCategory::Action, "nested_frame");
    clk.advance_ms(2.0);
    recurse_spans(clk, depth + 1, max_depth);
    clk.advance_ms(1.0);
}

PETIT_TEST(DeepNestingBeyond32FramesDoesNotOverflowOrCorrupt) {
    FakeNsClock clk;
    OperationTracer tracer("PetitRecovery", "PetitRecovery", "lifecycle",
                           {}, &FakeNsClock::now_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);

    constexpr int kDepth = 40;
    recurse_spans(clk, 0, kDepth);

    EXPECT_EQ(tracer.stack_depth(), 0u);
    EXPECT_EQ(tracer.max_stack_depth_reached(), kOpTracerMaxStackDepth);
    EXPECT_EQ(tracer.stack_overflow_count(), static_cast<std::uint64_t>(kDepth - kOpTracerMaxStackDepth));

    const TaskTimingSnapshot snap = tracer.snapshot_task_timing();
    const auto* b = find_bucket(snap, OpCategory::Action, "nested_frame");
    EXPECT_TRUE(b != nullptr);
    // 只有前 32 层正常入栈提交；第 33..40 层的耗时归属在第 32 层的 exclusive 内，全树总 excl == 40 * 3ms = 120ms。
    EXPECT_EQ(b->count, static_cast<std::uint64_t>(kOpTracerMaxStackDepth));
    EXPECT_NEAR(b->excl_ms, 120.0, 1e-3);
}

// ---- 4. 64 槽满溢流安全聚合入同类别 other 槽 ----

PETIT_TEST(BucketOverflowBeyond64AggregatesIntoCategoryOtherSafely) {
    FakeNsClock clk;
    OperationTracer tracer("PetitAutoCooking", "PetitAutoCooking", "craft_shop",
                           {}, &FakeNsClock::now_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);

    // 写入 80 个唯一 tag：前 64 个占满主表，后 16 个（8 个 Action + 8 个 Capture）安全归入同类别 other 溢流槽。
    for (int i = 0; i < 64; ++i) {
        const std::string tag = "op_" + std::to_string(i);
        ScopedOpSpan span(OpCategory::Action, tag);
        clk.advance_ms(1.0);
    }
    for (int i = 0; i < 8; ++i) {
        const std::string tag = "extra_act_" + std::to_string(i);
        ScopedOpSpan span(OpCategory::Action, tag);
        clk.advance_ms(2.0);
    }
    for (int i = 0; i < 8; ++i) {
        const std::string tag = "extra_cap_" + std::to_string(i);
        ScopedOpSpan span(OpCategory::Capture, tag);
        clk.advance_ms(3.0);
    }

    EXPECT_EQ(tracer.distinct_bucket_count(), kOpTracerMaxBuckets);
    EXPECT_EQ(tracer.bucket_overflow_count(), 16u);

    const TaskTimingSnapshot snap = tracer.snapshot_task_timing();
    const auto* ov_act = find_bucket(snap, OpCategory::Action, "other");
    const auto* ov_cap = find_bucket(snap, OpCategory::Capture, "other");
    EXPECT_TRUE(ov_act != nullptr);
    EXPECT_TRUE(ov_cap != nullptr);
    EXPECT_EQ(ov_act->count, 8u);
    EXPECT_NEAR(ov_act->excl_ms, 16.0, 1e-3);
    EXPECT_EQ(ov_cap->count, 8u);
    EXPECT_NEAR(ov_cap->excl_ms, 24.0, 1e-3);

    std::uint64_t total_calls = 0;
    double total_excl = 0.0;
    for (const auto& b : snap.ops) {
        total_calls += b.count;
        total_excl += b.excl_ms;
    }
    EXPECT_EQ(total_calls, 80u);
    EXPECT_NEAR(total_excl, 64.0 + 16.0 + 24.0, 1e-3);
}

// ---- 5. PauseScope 冻结活跃时钟（含嵌套 Pause） ----

PETIT_TEST(PauseScopeFreezesActiveClockAcrossSpansAndRounds) {
    FakeNsClock clk;
    MetricSink sink;
    OperationTracer tracer("PetitCoastalFishing", "PetitCoastalFishing", "fishing",
                           sink.make_emitter(), &FakeNsClock::now_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);

    {
        PETIT_OP_ROUND(tracer);
        ScopedOpSpan work(OpCategory::Action, "patrol");
        clk.advance_ms(20.0);
        {
            PauseScope p1(&tracer);
            EXPECT_TRUE(tracer.is_paused());
            clk.advance_ms(300.0);
            {
                PauseScope p2; // 通过 thread_local 嵌套暂停
                clk.advance_ms(200.0);
            }
            EXPECT_TRUE(tracer.is_paused());
            clk.advance_ms(100.0);
        }
        EXPECT_FALSE(tracer.is_paused());
        clk.advance_ms(30.0);
    }

    EXPECT_NEAR(tracer.paused_ms(), 600.0, 1e-3);
    EXPECT_NEAR(tracer.elapsed_ms(), 50.0, 1e-3);

    const TaskTimingSnapshot snap = tracer.snapshot_task_timing();
    const auto* b_patrol = find_bucket(snap, OpCategory::Action, "patrol");
    EXPECT_TRUE(b_patrol != nullptr);
    EXPECT_NEAR(b_patrol->total_ms, 50.0, 1e-3);
    EXPECT_NEAR(b_patrol->excl_ms, 50.0, 1e-3);

    const auto rounds = sink.find_by_event("round_metrics");
    EXPECT_EQ(rounds.size(), 1u);
    EXPECT_NEAR(rounds[0]->find("round_ms")->as_double(), 50.0, 1e-2);
}

// ---- 6. Reservoir 128-float 样本窗 p50 / p95 精度 ----

PETIT_TEST(ReservoirP50AndP95AccuracyBounded128) {
    FakeNsClock clk;
    OperationTracer tracer("PetitWoodcut", "PetitWoodcut", "woodcutting",
                           {}, &FakeNsClock::now_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);

    // (a) <= 128 样本（1..100ms 线性分布）：全保留，精确命中 p50/p95/avg/max。
    for (int ms = 1; ms <= 100; ++ms) {
        ScopedOpSpan span(OpCategory::Inference, "exact_100");
        clk.advance_ms(static_cast<double>(ms));
    }

    // (b) 500 样本（触发 Algorithm R 有界 128 水塘采样）：验证无崩溃且分位数收敛在合理误差带内。
    for (int i = 1; i <= 500; ++i) {
        ScopedOpSpan span(OpCategory::Inference, "reservoir_500");
        // 1..100ms 周期分布重复 5 次，理论中位数 50.5ms，P95 约 95.5ms。
        const int v = ((i - 1) % 100) + 1;
        clk.advance_ms(static_cast<double>(v));
    }

    const TaskTimingSnapshot snap = tracer.snapshot_task_timing();
    const auto* b100 = find_bucket(snap, OpCategory::Inference, "exact_100");
    EXPECT_TRUE(b100 != nullptr);
    EXPECT_EQ(b100->count, 100u);
    EXPECT_NEAR(b100->avg_ms, 50.5, 1e-2);
    EXPECT_NEAR(b100->min_ms, 1.0, 1e-2);
    EXPECT_NEAR(b100->max_ms, 100.0, 1e-2);
    EXPECT_TRUE(b100->p50_ms >= 50.0 && b100->p50_ms <= 51.0);
    EXPECT_TRUE(b100->p95_ms >= 95.0 && b100->p95_ms <= 96.0);

    const auto* b500 = find_bucket(snap, OpCategory::Inference, "reservoir_500");
    EXPECT_TRUE(b500 != nullptr);
    EXPECT_EQ(b500->count, 500u);
    EXPECT_NEAR(b500->avg_ms, 50.5, 1e-2);
    EXPECT_NEAR(b500->max_ms, 100.0, 1e-2);
    EXPECT_TRUE(b500->p50_ms >= 35.0 && b500->p50_ms <= 65.0);
    EXPECT_TRUE(b500->p95_ms >= 82.0 && b500->p95_ms <= 100.0);
    EXPECT_TRUE(b500->p50_ms <= b500->p95_ms);
    EXPECT_TRUE(b500->p95_ms <= b500->max_ms + 1e-3);
}

// ---- 7. round_metrics 节流 + 慢轮判定 + task_timing JSON 降序 + 零 PII 净化 ----

PETIT_TEST(RoundMetricsThrottleSlowRoundTaskTimingOrderAndZeroPii) {
    FakeNsClock clk;
    MetricSink sink;
    OperationTracer tracer("PetitFixedFishing", "PetitFixedFishing", "fishing",
                           sink.make_emitter(), &FakeNsClock::now_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);

    // 跑 12 轮：
    // - 轮 1, 2, 3：前 3 轮必报（各 100ms）
    // - 轮 4：人为 2600ms >= 2500ms -> slow_round=true 立即上报
    // - 轮 5：每 5 轮必报（100ms）
    // - 轮 6：100ms（不报）
    // - 轮 7：320ms > 2.0 * median(100ms) -> slow_round=true 立即上报
    // - 轮 8, 9：100ms（不报）
    // - 轮 10：每 5 轮必报（100ms）
    // - 轮 11, 12：100ms（不报）
    for (int r = 1; r <= 12; ++r) {
        RoundScope round(tracer);
        EXPECT_EQ(current_log_context().round_index, r);

        if (r == 4) {
            ScopedOpSpan s(OpCategory::Navigation, "slow_nav");
            clk.advance_ms(2600.0);
        } else if (r == 7) {
            ScopedOpSpan s(OpCategory::Inference, "fish_det");
            s.set_inference_meta("NNAPI", r == 7);
            clk.advance_ms(320.0);
        } else {
            {
                ScopedOpSpan s1(OpCategory::Capture, "frame");
                clk.advance_ms(40.0);
            }
            {
                ScopedOpSpan s2(OpCategory::Touch, "click");
                clk.advance_ms(60.0);
            }
        }
    }

    // 故意注入一个含脏字符/疑似敏感字符串的 tag，验证白名单净化零 PII 泄露。
    {
        ScopedOpSpan dirty(OpCategory::Ocr, "ocr:uid=987654321/敏感文本 token");
        clk.advance_ms(15.0);
    }

    EXPECT_TRUE(tracer.flush_task_timing());
    // 幂等验证：二次 flush 不重复发射。
    EXPECT_FALSE(tracer.flush_task_timing());

    // 校验 round_metrics 触发轮次：[1, 2, 3, 4(slow), 5, 7(slow), 10] 共 7 条。
    const auto round_evs = sink.find_by_event("round_metrics");
    EXPECT_EQ(round_evs.size(), 7u);
    constexpr std::array<int, 7> kExpectedRounds = {1, 2, 3, 4, 5, 7, 10};
    constexpr std::array<bool, 7> kExpectedSlow = {false, false, false, true, false, true, false};

    for (std::size_t i = 0; i < kExpectedRounds.size(); ++i) {
        const JsonValue& ev = *round_evs[i];
        EXPECT_EQ(ev.find("schema_version")->as_int(), 2);
        EXPECT_EQ(ev.find("task")->as_string(), std::string("PetitFixedFishing"));
        EXPECT_EQ(ev.find("domain")->as_string(), std::string("fishing"));
        EXPECT_EQ(ev.find("round_index")->as_int(), kExpectedRounds[i]);
        EXPECT_EQ(ev.find("slow_round")->as_bool(), kExpectedSlow[i]);

        const auto* ops = ev.find("ops");
        EXPECT_TRUE(ops != nullptr && ops->is_array() && !ops->as_array().empty());
        // 第 4 轮只有 slow_nav 与 round，绝不含未在当轮调用的 frame/click。
        if (kExpectedRounds[i] == 4) {
            EXPECT_TRUE(find_op_json(*ops, "navigation", "slow_nav") != nullptr);
            EXPECT_TRUE(find_op_json(*ops, "capture", "frame") == nullptr);
            EXPECT_TRUE(find_op_json(*ops, "touch", "click") == nullptr);
        }
        // 第 1 轮应包含 frame 与 click，且验证必需字段齐全。
        if (kExpectedRounds[i] == 1) {
            const auto* frame_op = find_op_json(*ops, "capture", "frame");
            EXPECT_TRUE(frame_op != nullptr);
            EXPECT_EQ(frame_op->find("n")->as_int(), 1);
            EXPECT_EQ(frame_op->find("err")->as_int(), 0);
            EXPECT_NEAR(frame_op->find("total_ms")->as_double(), 40.0, 1e-2);
            EXPECT_NEAR(frame_op->find("excl_ms")->as_double(), 40.0, 1e-2);
            EXPECT_NEAR(frame_op->find("max_ms")->as_double(), 40.0, 1e-2);
        }
    }

    // 校验 task_timing 字段完整性、excl_ms 严格降序与零 PII。
    const auto timing_evs = sink.find_by_event("task_timing");
    EXPECT_EQ(timing_evs.size(), 1u);
    const JsonValue& tt = *timing_evs[0];
    EXPECT_EQ(tt.find("schema_version")->as_int(), 2);
    EXPECT_EQ(tt.find("task")->as_string(), std::string("PetitFixedFishing"));
    EXPECT_EQ(tt.find("action")->as_string(), std::string("PetitFixedFishing"));
    EXPECT_EQ(tt.find("domain")->as_string(), std::string("fishing"));
    EXPECT_EQ(tt.find("rounds")->as_int(), 12);
    EXPECT_NEAR(tt.find("elapsed_ms")->as_double(), 3935.0, 1e-1);

    const auto* ops = tt.find("ops");
    EXPECT_TRUE(ops != nullptr && ops->is_array() && !ops->as_array().empty());

    double prev_excl = 1e18;
    for (const auto& op : ops->as_array()) {
        const double cur_excl = op.find("excl_ms")->as_double();
        EXPECT_TRUE(cur_excl <= prev_excl + 1e-6);
        prev_excl = cur_excl;
        EXPECT_TRUE(op.find("cat") != nullptr);
        EXPECT_TRUE(op.find("tag") != nullptr);
        EXPECT_TRUE(op.find("n") != nullptr);
        EXPECT_TRUE(op.find("err") != nullptr);
        if (op.find("cat")->as_string() == "inference") {
            EXPECT_TRUE(op.find("cold") != nullptr);
            EXPECT_TRUE(op.find("ep") != nullptr);
        }
        EXPECT_TRUE(op.find("total_ms") != nullptr);
        EXPECT_TRUE(op.find("avg_ms") != nullptr);
        EXPECT_TRUE(op.find("p50_ms") != nullptr);
        EXPECT_TRUE(op.find("p95_ms") != nullptr);
        EXPECT_TRUE(op.find("max_ms") != nullptr);

        // 零 PII 校验：任何 tag 仅含安全 ASCII [a-zA-Z0-9_]（与 Kotlin SAFE_TELEMETRY_TAG_RE 对齐）。
        const std::string tag_s = op.find("tag")->as_string();
        EXPECT_TRUE(!tag_s.empty());
        for (char c : tag_s) {
            const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                              (c >= '0' && c <= '9') || c == '_';
            EXPECT_TRUE(safe);
        }
    }

    // 确认整条序列化行中不含原始敏感内容。
    for (const auto& line : sink.raw_lines) {
        EXPECT_TRUE(line.find("987654321") == std::string::npos);
        EXPECT_TRUE(line.find("敏感文本") == std::string::npos);
        EXPECT_TRUE(line.find("token") == std::string::npos);
    }

    // 确认首项为耗时最高的 slow_nav (excl_ms = 2600ms)。
    EXPECT_EQ(ops->as_array()[0].find("tag")->as_string(), std::string("slow_nav"));
    const auto* inf_op = find_op_json(*ops, "inference", "fish_det");
    EXPECT_TRUE(inf_op != nullptr);
    EXPECT_EQ(inf_op->find("ep")->as_string(), std::string("NNAPI"));
    EXPECT_EQ(inf_op->find("cold")->as_int(), 1);
}

// ---- 8. PETIT_OP_TRACE=0 环境变量关闭开关 ----

PETIT_TEST(EnvSwitchDisablesTracingAndRestoresCleanly) {
    ScopedEnvGuard env_guard("PETIT_OP_TRACE");
    set_env_var("PETIT_OP_TRACE", "0");
    OperationTracer::refresh_enabled_from_env();
    EXPECT_FALSE(OperationTracer::is_enabled());

    FakeNsClock clk;
    MetricSink sink;
    OperationTracer tracer("PetitClaimMail", "PetitClaimMail", "routine",
                           sink.make_emitter(), &FakeNsClock::now_ns, &clk);
    EXPECT_FALSE(tracer.enabled());
    ScopedOpTracerBinding bind(&tracer);

    {
        RoundScope round(tracer);
        EXPECT_FALSE(round.active());
        ScopedOpSpan span(OpCategory::Action, "claim_mail");
        EXPECT_FALSE(span.active());
        clk.advance_ms(50.0);
    }
    EXPECT_FALSE(tracer.flush_task_timing());
    EXPECT_TRUE(sink.events.empty());
    EXPECT_TRUE(tracer.snapshot_task_timing().ops.empty());

    // 恢复开启状态。
    set_env_var("PETIT_OP_TRACE", "1");
    OperationTracer::refresh_enabled_from_env();
    EXPECT_TRUE(OperationTracer::is_enabled());
}

// ---- 9. thread_local 绑定与无重叠 sleep 桶验证 ----
PETIT_TEST(ThreadLocalBindingAndNoOverlapSleepBucket) {
    FakeNsClock ns_clk;
    FakeSimClock sim_clk(&ns_clk);
    OperationTracer outer("OuterTask", "OuterTask", "routine", {}, &FakeNsClock::now_ns, &ns_clk);
    OperationTracer inner("InnerTask", "InnerTask", "routine", {}, &FakeNsClock::now_ns, &ns_clk);
    EXPECT_TRUE(current_op_tracer() == nullptr);
    {
        ScopedOpTracerBinding b1(&outer);
        EXPECT_EQ(current_op_tracer(), &outer);
        {
            ScopedOpTracerBinding b2(&inner);
            EXPECT_EQ(current_op_tracer(), &inner);
            EXPECT_TRUE(sleep_interruptible(&sim_clk, 0.08, [] { return false; }, 0.04));
        }
        EXPECT_EQ(current_op_tracer(), &outer);
    }
    EXPECT_TRUE(current_op_tracer() == nullptr);
    const TaskTimingSnapshot snap = inner.snapshot_task_timing();
    const auto* sl = find_bucket(snap, OpCategory::SleepWait, "sleep");
    EXPECT_TRUE(sl != nullptr);
    EXPECT_EQ(sl->count, 2u);
    EXPECT_NEAR(sl->total_ms, 80.0, 1e-1);
    EXPECT_NEAR(sl->excl_ms, 80.0, 1e-1);
    // 严禁出现与底层 sleep 语义重叠的 sleep_wait 桶。
    EXPECT_TRUE(find_bucket(snap, OpCategory::SleepWait, "sleep_wait") == nullptr);
    EXPECT_TRUE(outer.snapshot_task_timing().ops.empty());
}

// ---- 10. 子目录模型名归一化（含 '/' '-' '.' 不塌缩为 unnamed，仍严守零 PII） ----
PETIT_TEST(ModelPathTagNormalizationPreservesSubdirNamesAndBlocksPii) {
    EXPECT_EQ(normalize_op_tag("detect/fishing/fish_det"), std::string("detect_fishing_fish_det"));
    EXPECT_EQ(normalize_op_tag("chop/chop-viewgen.v2"), std::string("chop_chop_viewgen_v2"));
    EXPECT_EQ(normalize_op_tag("/seg//beach_v1/"), std::string("seg_beach_v1"));
    EXPECT_EQ(normalize_op_tag("detect/uid_123456789"), std::string("unnamed"));
    EXPECT_EQ(normalize_op_tag("ocr/敏感文本 token"), std::string("unnamed"));
    EXPECT_EQ(normalize_op_tag("///---...", "ort_model"), std::string("ort_model"));

    FakeNsClock clk;
    MetricSink sink;
    OperationTracer tracer("PetitCoastalFishing", "PetitCoastalFishing", "fishing",
                           sink.make_emitter(), &FakeNsClock::now_ns, &clk);
    ScopedOpTracerBinding bind(&tracer);
    {
        const std::string tag1 = normalize_op_tag("detect/fishing/fish_det", "ort_model");
        ScopedOpSpan s1(OpCategory::Inference, tag1);
        s1.set_inference_meta("XNNPACK", true);
        clk.advance_ms(18.0);
    }
    {
        const std::string tag2 = normalize_op_tag("seg/coastal-water.v1", "ort_model");
        ScopedOpSpan s2(OpCategory::Inference, tag2);
        s2.set_inference_meta("NNAPI", false);
        clk.advance_ms(22.0);
    }
    EXPECT_TRUE(tracer.flush_task_timing());
    const auto evs = sink.find_by_event("task_timing");
    EXPECT_EQ(evs.size(), 1u);
    const auto* ops = evs[0]->find("ops");
    EXPECT_TRUE(ops != nullptr);
    EXPECT_TRUE(find_op_json(*ops, "inference", "detect_fishing_fish_det") != nullptr);
    EXPECT_TRUE(find_op_json(*ops, "inference", "seg_coastal_water_v1") != nullptr);
    EXPECT_TRUE(find_op_json(*ops, "inference", "unnamed") == nullptr);
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
            ++failed;
        } catch (...) {
            std::cerr << "[FAIL] " << tc.name << ": unknown exception\n";
            ++failed;
        }
    }
    std::cout << "[u2_op_tracer] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
