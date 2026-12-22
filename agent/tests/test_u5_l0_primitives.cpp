#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>

// 物理验证 Phase U5 新增 L0 原语仅依赖 petit_common（零向上依赖 L1/L2/L3）。
#include "petit/common/io/binary_le.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/math/checked.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/json_lite.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

void test_binary_le_signed_and_float() {
    using namespace petit::common;

    // 1) read_le_i16：0、正数、负数、INT16_MIN/MAX 及非对齐偏移
    std::array<std::uint8_t, 12> buf{};
    const auto put_u16 = [&](std::size_t off, std::uint16_t v) {
        buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
        buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    };
    put_u16(0, 0x0000u);
    put_u16(2, 0x7FFFu);
    put_u16(4, 0x8000u);
    put_u16(6, 0xFFFFu);
    put_u16(9, 0xFCD6u); // 非对齐偏移 -810（与 offset 6..7 互不重叠）
    expect_true(read_le_i16(buf.data() + 0) == 0, "read_le_i16(0)");
    expect_true(read_le_i16(buf.data() + 2) == 32767, "read_le_i16(INT16_MAX)");
    expect_true(read_le_i16(buf.data() + 4) == -32768, "read_le_i16(INT16_MIN)");
    expect_true(read_le_i16(buf.data() + 6) == static_cast<std::int16_t>(-1), "read_le_i16(-1)");
    expect_true(read_le_i16(buf.data() + 9) == static_cast<std::int16_t>(-810), "read_le_i16 unaligned -810");

    // 2) read_le_i32：0、INT32_MAX、INT32_MIN、-1 与非对齐偏移
    std::array<std::uint8_t, 24> i32_buf{};
    auto put_u32 = [&](std::size_t off, std::uint32_t v) {
        i32_buf[off] = static_cast<std::uint8_t>(v & 0xFFu);
        i32_buf[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
        i32_buf[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
        i32_buf[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
    };
    put_u32(0, 0x00000000u);
    put_u32(4, 0x7FFFFFFFu);
    put_u32(8, 0x80000000u);
    put_u32(12, 0xFFFFFFFFu);
    put_u32(17, 0xFFFE7960u); // -100000，非对齐
    expect_true(read_le_i32(i32_buf.data() + 0) == 0, "read_le_i32(0)");
    expect_true(read_le_i32(i32_buf.data() + 4) == std::numeric_limits<std::int32_t>::max(), "read_le_i32(MAX)");
    expect_true(read_le_i32(i32_buf.data() + 8) == std::numeric_limits<std::int32_t>::min(), "read_le_i32(MIN)");
    expect_true(read_le_i32(i32_buf.data() + 12) == -1, "read_le_i32(-1)");
    expect_true(read_le_i32(i32_buf.data() + 17) == -100000, "read_le_i32 unaligned -100000");

    // 3) read_le_f32：正负有限数、-0.0f、+inf、NaN 与非对齐偏移
    std::array<std::uint8_t, 24> f32_buf{};
    auto put_f32 = [&](std::size_t off, float v) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        f32_buf[off] = static_cast<std::uint8_t>(bits & 0xFFu);
        f32_buf[off + 1] = static_cast<std::uint8_t>((bits >> 8) & 0xFFu);
        f32_buf[off + 2] = static_cast<std::uint8_t>((bits >> 16) & 0xFFu);
        f32_buf[off + 3] = static_cast<std::uint8_t>((bits >> 24) & 0xFFu);
    };
    put_f32(1, -42.25f);
    put_f32(5, -0.0f);
    put_f32(9, std::numeric_limits<float>::infinity());
    put_f32(13, std::numeric_limits<float>::quiet_NaN());
    expect_true(read_le_f32(f32_buf.data() + 1) == -42.25f, "read_le_f32 unaligned -42.25f");
    const float nz = read_le_f32(f32_buf.data() + 5);
    expect_true(nz == 0.0f && std::signbit(nz), "read_le_f32(-0.0f) preserves signbit");
    expect_true(std::isinf(read_le_f32(f32_buf.data() + 9)) && read_le_f32(f32_buf.data() + 9) > 0.0f,
                "read_le_f32(+inf)");
    expect_true(std::isnan(read_le_f32(f32_buf.data() + 13)), "read_le_f32(NaN)");
}

template <typename T>
concept SupportsCheckedAdd = requires(T a, T b, T& out) { petit::common::checked_add(a, b, out); };

template <typename T>
concept SupportsCheckedMul = requires(T a, T b, T& out) { petit::common::checked_mul(a, b, out); };

static_assert(SupportsCheckedAdd<std::size_t>);
static_assert(SupportsCheckedMul<std::uint32_t>);
static_assert(!SupportsCheckedAdd<bool>);
static_assert(!SupportsCheckedMul<bool>);
static_assert(!SupportsCheckedAdd<int>);
static_assert(!SupportsCheckedMul<int>);

void test_checked_math_overflow() {
    using namespace petit::common;

    std::size_t out = 123u;
    const std::size_t kMaxSz = std::numeric_limits<std::size_t>::max();
    expect_true(checked_add(std::size_t{40}, std::size_t{2}, out) && out == 42u, "checked_add basic");
    expect_true(checked_add(kMaxSz, std::size_t{0}, out) && out == kMaxSz, "checked_add max+0");
    out = 999u;
    expect_true(!checked_add(kMaxSz, std::size_t{1}, out) && out == 999u,
                "checked_add overflow preserves out");
    // 混合宽度参数 (size_t, uint32_t, size_t&) 通过 type_identity_t 正常推导。
    const std::uint32_t u32_delta = 100u;
    expect_true(checked_add(std::size_t{20}, u32_delta, out) && out == 120u,
                "checked_add mixed size_t + uint32_t");

    std::uint32_t u32_out = 77u;
    const std::uint32_t kMaxU32 = std::numeric_limits<std::uint32_t>::max();
    expect_true(!checked_add(kMaxU32 - 5u, std::uint32_t{6u}, u32_out) && u32_out == 77u,
                "checked_add uint32 overflow");

    out = 555u;
    expect_true(checked_mul(std::size_t{0}, kMaxSz, out) && out == 0u, "checked_mul 0 * max");
    expect_true(checked_mul(kMaxSz, std::size_t{0}, out) && out == 0u, "checked_mul max * 0");
    expect_true(checked_mul(kMaxSz, std::size_t{1}, out) && out == kMaxSz, "checked_mul max * 1");
    out = 888u;
    expect_true(!checked_mul(kMaxSz / 2u + 1u, std::size_t{2}, out) && out == 888u,
                "checked_mul overflow preserves out");

    std::uint16_t u16_out = 11u;
    expect_true(checked_mul(std::uint16_t{256u}, std::uint16_t{255u}, u16_out) && u16_out == 65280u,
                "checked_mul uint16 valid");
    u16_out = 11u;
    expect_true(!checked_mul(std::uint16_t{256u}, std::uint16_t{256u}, u16_out) && u16_out == 11u,
                "checked_mul uint16 overflow preserves out");
}

void test_timing_utc8_and_sun_hours() {
    using namespace petit::common;

    // epoch 0 = 1970-01-01 00:00:00 UTC = 08:00 UTC+8 = 480 min
    expect_true(utc8_minute_of_day(0) == 480, "utc8_minute_of_day(0) == 480");
    expect_true(utc8_minute_of_day(16 * 3600) == 0, "utc8_minute_of_day(16:00 UTC) == 0");
    expect_true(utc8_minute_of_day(16 * 3600 - 1) == 1439, "utc8_minute_of_day(15:59:59 UTC) == 1439");
    expect_true(utc8_minute_of_day(16 * 3600 - 60) == 1439, "utc8_minute_of_day(15:59:00 UTC) == 1439");
    expect_true(utc8_minute_of_day(-8 * 3600) == 0, "utc8_minute_of_day(-8h) == 0");
    expect_true(utc8_minute_of_day(-8 * 3600 - 1) == 1439, "utc8_minute_of_day(-8h-1s) == 1439");
    const int max_m = utc8_minute_of_day(std::numeric_limits<std::int64_t>::max());
    const int min_m = utc8_minute_of_day(std::numeric_limits<std::int64_t>::min());
    expect_true(max_m >= 0 && max_m < 1440, "utc8_minute_of_day(INT64_MAX) in [0,1439]");
    expect_true(min_m >= 0 && min_m < 1440, "utc8_minute_of_day(INT64_MIN) in [0,1439]");

    // parse_sun_hours_hhmm
    int rise = -1, set = -1;
    expect_true(parse_sun_hours_hhmm("06:30-17:45", rise, set) && rise == 390 && set == 1065,
                "parse_sun_hours_hhmm valid");
    expect_true(parse_sun_hours_hhmm("00:00-23:59", rise, set) && rise == 0 && set == 1439,
                "parse_sun_hours_hhmm day bounds");
    // 跨午夜区间只要日出 != 日落也应合法
    expect_true(parse_sun_hours_hhmm("22:00-06:00", rise, set) && rise == 1320 && set == 360,
                "parse_sun_hours_hhmm wraparound allowed");

    // 失败样例：必须返回 false 且不篡改已有 rise/set
    rise = 333;
    set = 777;
    const std::array<std::string_view, 9> kBad = {
        "", "7:00-16:00", "07:00-07:00", "24:00-16:00",
        "07:00-16:60", "+7:00-16:00", "07:00_16:00", " 07:00-16:00", "ab:cd-ef:gh",
    };
    for (std::string_view bad : kBad) {
        expect_true(!parse_sun_hours_hhmm(bad, rise, set), "parse_sun_hours_hhmm rejects invalid");
        expect_true(rise == 333 && set == 777, "parse_sun_hours_hhmm preserves out on failure");
    }
}

void test_json_extract_int64() {
    auto parsed = petit::parse_json(
        R"({"pos": 9007199254740991, "neg": -123456789012, "num_str": "42",)"
        R"( "big_str": "9007199254740993", "i64_max": "9223372036854775807",)"
        R"( "i64_min": "-9223372036854775808", "str_ovf": "9223372036854775808",)"
        R"( "num_ovf": 1e20, "num_neg_ovf": -1e20, "bad_str": "abc"})");
    expect_true(parsed.ok(), "parse_json valid");
    expect_true(petit::common::json_int64(parsed.value, "pos", 0) == 9007199254740991LL, "json_int64 pos");
    expect_true(petit::common::json_int64(parsed.value, "neg", 0) == -123456789012LL, "json_int64 neg");
    expect_true(petit::common::json_int64(parsed.value, "num_str", 77LL) == 42LL, "json_int64 numeric string");
    expect_true(petit::common::json_int64(parsed.value, "big_str", 0LL) == 9007199254740993LL,
                "json_int64 >2^53 string exact");
    expect_true(petit::common::json_int64(parsed.value, "i64_max", 0LL) == std::numeric_limits<std::int64_t>::max(),
                "json_int64 INT64_MAX string");
    expect_true(petit::common::json_int64(parsed.value, "i64_min", 0LL) == std::numeric_limits<std::int64_t>::min(),
                "json_int64 INT64_MIN string");
    expect_true(petit::common::json_int64(parsed.value, "str_ovf", 55LL) == 55LL, "json_int64 string overflow fallback");
    expect_true(petit::common::json_int64(parsed.value, "num_ovf", 66LL) == 66LL, "json_int64 number overflow fallback");
    expect_true(petit::common::json_int64(parsed.value, "num_neg_ovf", 67LL) == 67LL,
                "json_int64 negative number overflow fallback");
    expect_true(petit::common::json_int64(parsed.value, "bad_str", 77LL) == 77LL, "json_int64 non-number fallback");
    expect_true(petit::common::json_int64(parsed.value, "missing", -9LL) == -9LL, "json_int64 missing fallback");
}

} // namespace

int main() {
    test_binary_le_signed_and_float();
    test_checked_math_overflow();
    test_timing_utc8_and_sun_hours();
    test_json_extract_int64();
    if (g_failures > 0) {
        std::cerr << "test_u5_l0_primitives FAILED (" << g_failures << " failures)\n";
        return 1;
    }
    std::cout << "test_u5_l0_primitives PASSED\n";
    return 0;
}
