#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "petit/harvest_toast_ocr.hpp"
#include "petit/json_lite.hpp"
#include "../src/tasks/fishing/core/fishing_metrics.hpp"

using namespace petit;

#define REQUIRE(expr)                                                                 \
    do {                                                                              \
        if (!(expr)) {                                                                \
            std::cerr << "REQUIRE failed at " << __FILE__ << ":" << __LINE__ << ": " \
                      << #expr << "\n";                                               \
            std::exit(1);                                                             \
        }                                                                             \
    } while (false)

namespace {

struct FakeClock : IClock {
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double dt) override { t += dt; }
};

JsonValue parse_last_metric(const std::vector<std::string>& logs) {
    constexpr std::string_view kPrefix = "@@PETIT:METRIC@@";
    for (auto it = logs.rbegin(); it != logs.rend(); ++it) {
        const auto pos = it->find(kPrefix);
        if (pos != std::string::npos) {
            auto parsed = parse_json(std::string_view(*it).substr(pos + kPrefix.size()));
            REQUIRE(parsed.ok());
            return parsed.value;
        }
    }
    REQUIRE(false);
    return JsonValue::object();
}

std::string str_field(const JsonValue& obj, std::string_view key) {
    const auto* v = obj.find(key);
    REQUIRE(v != nullptr && v->is_string());
    return v->as_string();
}

std::int64_t i64_field(const JsonValue& obj, std::string_view key) {
    const auto* v = obj.find(key);
    REQUIRE(v != nullptr && v->is_number());
    return v->as_int64();
}

int int_field(const JsonValue& obj, std::string_view key) {
    const auto* v = obj.find(key);
    REQUIRE(v != nullptr && v->is_number());
    return v->as_int();
}

bool bool_field(const JsonValue& obj, std::string_view key) {
    const auto* v = obj.find(key);
    REQUIRE(v != nullptr && v->is_bool());
    return v->as_bool();
}

void test_strategy_meta_and_model_fallback() {
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::V034Classic) == "v034_classic");
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::MobileRefined) == "mobile_refined");
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::CenterRecheck) == "center_recheck");
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::FlickCast) == "flick_cast");
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::V037FastPrecise) == "v037_fast_precise");
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::V040Adaptive) == "v040_adaptive");
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::AdaptiveFlick) == "adaptive_flick");
    REQUIRE(detail::cast_strategy_wire_name(CastStrategy::IndependentReticle) == "independent_reticle");

    REQUIRE(detail::format_effective_line_model("v4", "v7", true, true) == "v4_fallback_v7");
    REQUIRE(detail::format_effective_line_model("v6", "v7", true, true) == "v6_fallback_v7");
    REQUIRE(detail::format_effective_line_model("v7", "v7", true, false) == "v7");
    REQUIRE(detail::format_effective_line_model("v7", "", false, false) == "cv");

    FakeClock clock;
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    {
        detail::FishSessionMetricGuard guard(ctx, "PetitInlandLakeFishing", "pond", clock.now_s(), [&]() {
            detail::FishSessionEndMetric m{};
            m.casts = 5;
            m.catches = 4;
            return m;
        });

        detail::FishSessionStrategyMeta meta{};
        meta.target_quality = "gold_priority";
        meta.patrol_strategy = "water_edge";
        meta.cast_strategy = detail::cast_strategy_wire_name(CastStrategy::V037FastPrecise);
        meta.line_model = detail::format_effective_line_model("v4", "v7", true, true);
        guard.set_strategy_meta(meta);

        JsonValue meta_json = parse_last_metric(logs);
        REQUIRE(str_field(meta_json, "phase") == "fish_session_meta");
        REQUIRE(str_field(meta_json, "target_quality") == "gold_priority");
        REQUIRE(str_field(meta_json, "patrol_strategy") == "water_edge");
        REQUIRE(str_field(meta_json, "cast_strategy") == "v037_fast_precise");
        REQUIRE(str_field(meta_json, "line_model") == "v4_fallback_v7");

        clock.sleep_s(12.5);
        guard.finish("completed");
    }

    JsonValue end_json = parse_last_metric(logs);
    REQUIRE(str_field(end_json, "phase") == "fish_session_end");
    REQUIRE(str_field(end_json, "target_quality") == "gold_priority");
    REQUIRE(str_field(end_json, "patrol_strategy") == "water_edge");
    REQUIRE(str_field(end_json, "cast_strategy") == "v037_fast_precise");
    REQUIRE(str_field(end_json, "line_model") == "v4_fallback_v7");
    REQUIRE(int_field(end_json, "catches") == 4);
}

void test_harvest_monotonic_upgrade_empty_and_pickup() {
    std::vector<std::string> logs;
    TaskContext ctx{};
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    HarvestObservation obs{};
    obs.matched = true;
    obs.canonical_name = "星光蝶";
    obs.kind = "insect";
    obs.rarity = "gold";
    obs.is_radiant = false;
    obs.is_new = false;
    obs.raw_text = "星光蝶";
    obs.source = "toast";

    HarvestToastOcr::emit_harvest_metric(ctx, obs, "sess-1", "record");
    JsonValue m1 = parse_last_metric(logs);
    REQUIRE(str_field(m1, "phase") == "harvest_item");
    REQUIRE(str_field(m1, "mode") == "record");
    const auto at1 = i64_field(m1, "at_us");
    REQUIRE(at1 > 0);

    obs.is_radiant = true;
    HarvestToastOcr::emit_harvest_metric(ctx, obs, "sess-1", "upgrade");
    JsonValue m2 = parse_last_metric(logs);
    REQUIRE(str_field(m2, "phase") == "harvest_item");
    REQUIRE(str_field(m2, "mode") == "upgrade");
    REQUIRE(bool_field(m2, "is_radiant") == true);
    const auto at2 = i64_field(m2, "at_us");
    REQUIRE(at2 > at1);

    HarvestToastOcr::emit_harvest_empty_session(ctx, "shore");
    JsonValue m3 = parse_last_metric(logs);
    REQUIRE(str_field(m3, "phase") == "harvest_session_reset");
    REQUIRE(str_field(m3, "kind") == "shore");
    REQUIRE(str_field(m3, "session_id") == "empty");
    REQUIRE(bool_field(m3, "caught") == false);
    const auto at3 = i64_field(m3, "at_us");
    REQUIRE(at3 > at2);

    HarvestToastOcr::emit_pickup_metric(ctx, "获得 蓝莓 x3", "pickup", 3);
    JsonValue m4 = parse_last_metric(logs);
    REQUIRE(str_field(m4, "phase") == "pickup_item");
    REQUIRE(str_field(m4, "raw_text") == "获得 蓝莓 x3");
    REQUIRE(str_field(m4, "source") == "pickup");
    REQUIRE(int_field(m4, "quantity") == 3);
    const auto at4 = i64_field(m4, "at_us");
    REQUIRE(at4 > at3);
}

} // namespace

int main() {
    test_strategy_meta_and_model_fallback();
    test_harvest_monotonic_upgrade_empty_and_pickup();
    std::cout << "test_unit4_stats_metrics: ALL PASSED\n";
    return 0;
}
