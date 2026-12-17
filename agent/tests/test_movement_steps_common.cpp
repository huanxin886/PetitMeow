#include "test_framework.hpp"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "petit/movement_steps_common.hpp"

using namespace petit;

namespace {

PETIT_TEST(movement_steps_common_parses_upstream_744_tuples_and_skips_off) {
    const std::string json =
        R"([["forward","1.25"],["off","bad"],["wait","0.01"],["left",30],["right",2.5],["backward",0.8]])";
    const auto r = parse_common_movement_steps(json);
    EXPECT_TRUE(r.ok());
    EXPECT_EQ(r.value.size(), 5u);
    EXPECT_TRUE(r.value[0].direction == CommonMoveDirection::Forward);
    EXPECT_EQ(r.value[0].duration_ms, 1250);
    EXPECT_TRUE(r.value[1].direction == CommonMoveDirection::Wait);
    EXPECT_EQ(r.value[1].duration_ms, 10);
    EXPECT_TRUE(r.value[2].direction == CommonMoveDirection::Left);
    EXPECT_EQ(r.value[2].duration_ms, 30000);
    EXPECT_TRUE(r.value[3].direction == CommonMoveDirection::Right);
    EXPECT_EQ(r.value[3].duration_ms, 2500);
    EXPECT_TRUE(r.value[4].direction == CommonMoveDirection::Backward);
    EXPECT_EQ(r.value[4].duration_ms, 800);

    const auto summary = summarize_common_movement_steps(r.value);
    EXPECT_EQ(summary.step_count, 5u);
    EXPECT_EQ(summary.total_duration_ms, 34560);
}

PETIT_TEST(movement_steps_common_parses_wrapper_object_and_custom_objects) {
    const std::string wrapped =
        R"({"custom_movement":true,"movements":"[[\"backward\",\"0.7\"],[\"right\",\"1\",true]]"})";
    const auto r1 = parse_common_movement_steps(wrapped);
    EXPECT_TRUE(r1.ok());
    EXPECT_EQ(r1.value.size(), 2u);
    EXPECT_TRUE(r1.value[0].direction == CommonMoveDirection::Backward);
    EXPECT_EQ(r1.value[0].duration_ms, 700);
    EXPECT_FALSE(r1.value[0].sprint);
    EXPECT_TRUE(r1.value[1].direction == CommonMoveDirection::Right);
    EXPECT_EQ(r1.value[1].duration_ms, 1000);
    EXPECT_TRUE(r1.value[1].sprint);

    const std::string disabled = R"({"custom_movement":false,"movements":[["forward","1"]]})";
    const auto r2 = parse_common_movement_steps(disabled);
    EXPECT_TRUE(r2.ok());
    EXPECT_TRUE(r2.value.empty());

    const std::string obj_fmt =
        R"([{"direction":"forward","durationMs":1500},{"dir":"angle","duration_s":0.5,"angle_deg":45,"sprint":true}])";
    const auto r3 = parse_common_movement_steps(obj_fmt);
    EXPECT_TRUE(r3.ok());
    EXPECT_EQ(r3.value.size(), 2u);
    EXPECT_EQ(r3.value[0].duration_ms, 1500);
    EXPECT_TRUE(r3.value[1].direction == CommonMoveDirection::Angle);
    EXPECT_EQ(r3.value[1].duration_ms, 500);
    EXPECT_NEAR(r3.value[1].angle_deg, 45.0, 1e-6);
    EXPECT_TRUE(r3.value[1].sprint);
}

PETIT_TEST(movement_steps_common_rejects_invalid_inputs) {
    const std::vector<std::string> bad_cases = {
        "{",
        "null",
        "123",
        "[{}]",
        R"([["Esc","1"]])",
        R"([["forward"]])",
        R"([["forward","0.001"]])",
        R"([["forward","30.01"]])",
        R"([["forward","nan"]])",
        R"([["forward",true]])",
        R"([["wait",-1]])",
        R"([["forward","0"]])",
        R"([["angle","1"]])",
        R"({"custom_movement":"yes","movements":[]})",
    };
    for (const auto& raw : bad_cases) {
        const auto r = parse_common_movement_steps(raw);
        EXPECT_FALSE(r.ok());
    }
}

PETIT_TEST(movement_steps_common_roundtrip_and_stick_angles) {
    const std::vector<CommonMovementStep> steps = {
        {CommonMoveDirection::Backward, 2000, 0.0, false},
        {CommonMoveDirection::Right, 700, 0.0, true},
        {CommonMoveDirection::Wait, 250, 0.0, false},
    };
    const std::string dumped = serialize_common_movement_steps_tuple_json(steps);
    EXPECT_EQ(dumped, R"([["backward","2"],["right","0.7",true],["wait","0.25"]])");

    const auto reparsed = parse_common_movement_steps(dumped);
    EXPECT_TRUE(reparsed.ok());
    EXPECT_EQ(reparsed.value.size(), 3u);
    EXPECT_EQ(reparsed.value[0].duration_ms, 2000);
    EXPECT_EQ(reparsed.value[1].duration_ms, 700);
    EXPECT_TRUE(reparsed.value[1].sprint);
    EXPECT_EQ(reparsed.value[2].duration_ms, 250);

    CommonMovementStep fwd{CommonMoveDirection::Forward, 1000, 0.0, false};
    CommonMovementStep right{CommonMoveDirection::Right, 1000, 0.0, false};
    EXPECT_NEAR(common_movement_step_stick_angle_rad(fwd), -3.14159265358979323846 * 0.5, 1e-6);
    EXPECT_NEAR(common_movement_step_stick_angle_rad(right), 0.0, 1e-6);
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
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_movement_steps_common] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
