#include "petit/frame_stamp.hpp"
#include "petit/tasks.hpp"
#include "test_framework.hpp"

#include <iostream>

namespace {

class StubStampedSource final : public petit::IFrameSource {
public:
    explicit StubStampedSource(petit::FrameStamp stamp) : stamp_(stamp) {}

    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(petit::Image(4, 4, 3));
    }

    petit::Result<petit::StampedFrame> capture_stamped() override {
        return petit::Result<petit::StampedFrame>::success(
            petit::StampedFrame{petit::Image(4, 4, 3), stamp_});
    }

private:
    petit::FrameStamp stamp_;
};

class LegacyUnstampedSource final : public petit::IFrameSource {
public:
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(petit::Image(4, 4, 3));
    }
};

PETIT_TEST(FrameStampFreshFrameAccepted) {
    petit::FrameStamp s{};
    s.protocol_version = petit::kFrameStampProtocolVersion;
    s.generation = 5;
    s.monotonic_ns = 10'000'000'000LL;
    s.frame_seq = 42;
    s.blank_seeded = false;

    const std::string wire = petit::serialize_frame_stamp_json(s);
    const petit::FrameStamp parsed = petit::parse_frame_stamp_json(wire);
    EXPECT_TRUE(parsed.is_known());
    EXPECT_EQ(parsed.protocol_version, 1u);
    EXPECT_EQ(parsed.generation, 5LL);
    EXPECT_EQ(parsed.monotonic_ns, 10'000'000'000LL);
    EXPECT_EQ(parsed.frame_seq, 42LL);
    EXPECT_FALSE(parsed.blank_seeded);

    petit::FrameFreshnessPolicy policy{};
    policy.max_age_ns = 500'000'000LL;
    policy.min_generation = 5;

    StubStampedSource src(parsed);
    auto res = src.capture_fresh(10'120'000'000LL, policy);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.value.stamp.frame_seq, 42LL);
}

PETIT_TEST(FrameStampLarge64BitTimestampsAndCountersPreserved) {
    // 覆盖 >2.147s (INT32_MAX ns) 的 64 位单调时间戳与大代次/大帧号，避免 as_int 溢出退化为 unknown。
    petit::FrameStamp day_uptime{};
    day_uptime.protocol_version = petit::kFrameStampProtocolVersion;
    day_uptime.generation = 5'000'000'000LL;
    day_uptime.monotonic_ns = 86'400'000'000'000LL; // 24h uptime in ns
    day_uptime.frame_seq = 9'000'000'000LL;
    day_uptime.blank_seeded = false;

    const std::string wire = petit::serialize_frame_stamp_json(day_uptime);
    const petit::FrameStamp parsed = petit::parse_frame_stamp_json(wire);
    EXPECT_TRUE(parsed.is_known());
    EXPECT_EQ(parsed.generation, 5'000'000'000LL);
    EXPECT_EQ(parsed.monotonic_ns, 86'400'000'000'000LL);
    EXPECT_EQ(parsed.frame_seq, 9'000'000'000LL);

    // 50 天单调运行时间（4.32e15 ns，在 IEEE-754 double 精确整数范围 2^53 内）与嵌套 frame_stamp 对象。
    const std::string nested_json =
        R"({"type":"android_accessibility","frame_stamp":{)"
        R"("frame_stamp_v":1,"generation":6000000001,"monotonic_ns":4320000000000000,)"
        R"("frame_seq":12000000007,"blank_seeded":false}})";
    const petit::FrameStamp nested = petit::parse_frame_stamp_json(nested_json);
    EXPECT_TRUE(nested.is_known());
    EXPECT_EQ(nested.generation, 6'000'000'001LL);
    EXPECT_EQ(nested.monotonic_ns, 4'320'000'000'000'000LL);
    EXPECT_EQ(nested.frame_seq, 12'000'000'007LL);

    petit::FrameFreshnessPolicy policy{};
    policy.max_age_ns = 250'000'000LL;
    policy.min_generation = 6'000'000'001LL;

    const auto fresh = petit::evaluate_frame_freshness(nested, 4'320'000'100'000'000LL, policy);
    EXPECT_EQ(fresh.status, petit::FrameFreshness::Fresh);
    EXPECT_EQ(fresh.age_ns, 100'000'000LL);

    const auto stale_age = petit::evaluate_frame_freshness(nested, 4'320'000'500'000'000LL, policy);
    EXPECT_EQ(stale_age.status, petit::FrameFreshness::StaleAge);

    policy.min_generation = 6'000'000'002LL;
    const auto stale_gen = petit::evaluate_frame_freshness(nested, 4'320'000'100'000'000LL, policy);
    EXPECT_EQ(stale_gen.status, petit::FrameFreshness::StaleGeneration);

    // 显式负单调时间戳仍须按未知帧拒绝。
    EXPECT_FALSE(petit::parse_frame_stamp_json(
                     R"({"frame_stamp_v":1,"generation":5000000000,"monotonic_ns":-1,"frame_seq":1})")
                     .is_known());
}

PETIT_TEST(FrameStampStaleAgeAndGenerationRejected) {
    petit::FrameStamp old_age{};
    old_age.protocol_version = 1u;
    old_age.generation = 5;
    old_age.monotonic_ns = 10'000'000'000LL;
    old_age.frame_seq = 10;

    petit::FrameFreshnessPolicy policy{};
    policy.max_age_ns = 250'000'000LL;
    policy.min_generation = 5;

    StubStampedSource age_src(old_age);
    auto age_res = age_src.capture_fresh(10'600'000'000LL, policy);
    EXPECT_FALSE(age_res.ok());
    EXPECT_EQ(age_res.error, std::string("stale_frame:stale_age"));

    petit::FrameStamp old_gen = old_age;
    old_gen.generation = 4;
    StubStampedSource gen_src(old_gen);
    auto gen_res = gen_src.capture_fresh(10'050'000'000LL, policy);
    EXPECT_FALSE(gen_res.ok());
    EXPECT_EQ(gen_res.error, std::string("stale_frame:stale_generation"));

    petit::FrameStamp blank = old_age;
    blank.blank_seeded = true;
    StubStampedSource blank_src(blank);
    auto blank_res = blank_src.capture_fresh(10'050'000'000LL, policy);
    EXPECT_FALSE(blank_res.ok());
    EXPECT_EQ(blank_res.error, std::string("stale_frame:blank_seeded"));
}

PETIT_TEST(FrameStampLegacyMissingFieldsTreatedAsUnknown) {
    // Missing version / fields / malformed JSON must never crash and must map to Unknown.
    EXPECT_FALSE(petit::parse_frame_stamp_json("").is_known());
    EXPECT_FALSE(petit::parse_frame_stamp_json("{bad json").is_known());
    EXPECT_FALSE(petit::parse_frame_stamp_json("{\"type\":\"android_accessibility\"}").is_known());
    EXPECT_FALSE(petit::parse_frame_stamp_json("{\"frame_stamp_v\":0,\"monotonic_ns\":100}").is_known());
    EXPECT_FALSE(petit::parse_frame_stamp_json("{\"frame_stamp_v\":1,\"generation\":3}").is_known());

    // Legacy IFrameSource without capture_stamped override falls back to Unknown and passes through.
    LegacyUnstampedSource legacy;
    petit::FrameFreshnessPolicy policy{};
    policy.max_age_ns = 100'000'000LL;
    policy.min_generation = 3;
    auto res = legacy.capture_fresh(99'000'000'000LL, policy);
    EXPECT_TRUE(res.ok());
    EXPECT_FALSE(res.value.stamp.is_known());
}

}  // namespace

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
        std::cerr << "[SUMMARY] test_frame_stamp FAILED (" << passed << " passed, " << failed << " failed)\n";
        return 1;
    }
    std::cout << "test_frame_stamp PASSED (" << passed << "/" << passed << ")\n";
    return 0;
}
