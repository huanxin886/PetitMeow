#include "petit/frame_stamp.hpp"
#include "petit/tasks.hpp"

#include <cassert>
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

void test_fresh_frame_accepted() {
    petit::FrameStamp s{};
    s.protocol_version = petit::kFrameStampProtocolVersion;
    s.generation = 5;
    s.monotonic_ns = 10'000'000'000LL;
    s.frame_seq = 42;
    s.blank_seeded = false;

    const std::string wire = petit::serialize_frame_stamp_json(s);
    const petit::FrameStamp parsed = petit::parse_frame_stamp_json(wire);
    assert(parsed.is_known());
    assert(parsed.protocol_version == 1u);
    assert(parsed.generation == 5);
    assert(parsed.monotonic_ns == 10'000'000'000LL);
    assert(parsed.frame_seq == 42);
    assert(!parsed.blank_seeded);

    petit::FrameFreshnessPolicy policy{};
    policy.max_age_ns = 500'000'000LL;
    policy.min_generation = 5;

    StubStampedSource src(parsed);
    auto res = src.capture_fresh(10'120'000'000LL, policy);
    assert(res.ok());
    assert(res.value.stamp.frame_seq == 42);
}

void test_stale_age_and_generation_rejected() {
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
    assert(!age_res.ok());
    assert(age_res.error == "stale_frame:stale_age");

    petit::FrameStamp old_gen = old_age;
    old_gen.generation = 4;
    StubStampedSource gen_src(old_gen);
    auto gen_res = gen_src.capture_fresh(10'050'000'000LL, policy);
    assert(!gen_res.ok());
    assert(gen_res.error == "stale_frame:stale_generation");

    petit::FrameStamp blank = old_age;
    blank.blank_seeded = true;
    StubStampedSource blank_src(blank);
    auto blank_res = blank_src.capture_fresh(10'050'000'000LL, policy);
    assert(!blank_res.ok());
    assert(blank_res.error == "stale_frame:blank_seeded");
}

void test_legacy_missing_fields_treated_as_unknown() {
    // Missing version / fields / malformed JSON must never crash and must map to Unknown.
    assert(!petit::parse_frame_stamp_json("").is_known());
    assert(!petit::parse_frame_stamp_json("{bad json").is_known());
    assert(!petit::parse_frame_stamp_json("{\"type\":\"android_accessibility\"}").is_known());
    assert(!petit::parse_frame_stamp_json("{\"frame_stamp_v\":0,\"monotonic_ns\":100}").is_known());
    assert(!petit::parse_frame_stamp_json("{\"frame_stamp_v\":1,\"generation\":3}").is_known());

    // Legacy IFrameSource without capture_stamped override falls back to Unknown and passes through.
    LegacyUnstampedSource legacy;
    petit::FrameFreshnessPolicy policy{};
    policy.max_age_ns = 100'000'000LL;
    policy.min_generation = 3;
    auto res = legacy.capture_fresh(99'000'000'000LL, policy);
    assert(res.ok());
    assert(!res.value.stamp.is_known());
}

}  // namespace

int main() {
    test_fresh_frame_accepted();
    test_stale_age_and_generation_rejected();
    test_legacy_missing_fields_treated_as_unknown();
    std::cout << "test_frame_stamp PASSED\n";
    return 0;
}
