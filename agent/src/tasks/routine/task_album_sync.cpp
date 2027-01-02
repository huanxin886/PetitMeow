#include "album_sync_internal.hpp"
#include "routine_common.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"

namespace petit {

namespace {

using namespace album_sync_detail;

inline constexpr double kLowConfidenceCropMinScore = 0.35;
inline constexpr double kLowConfidenceCropMaxScore = 0.70;
inline constexpr double kPi = 3.14159265358979323846;

// 标准 ITU-T T.81 Zig-Zag 索引映射（natural index = row * 8 + col）
inline constexpr std::array<std::uint8_t, 64> kJpegZigZag = {
    0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

inline constexpr std::array<std::uint8_t, 64> kStdLumaQuant = {
    16, 11, 10, 16,  24,  40,  51,  61,
    12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,
    14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,
    24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99,
};

inline constexpr std::array<std::uint8_t, 64> kStdChromaQuant = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
};

inline constexpr std::array<std::uint8_t, 16> kDcLumaBits = {
    0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0,
};
inline constexpr std::array<std::uint8_t, 12> kDcLumaVals = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
};

inline constexpr std::array<std::uint8_t, 16> kDcChromaBits = {
    0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
};
inline constexpr std::array<std::uint8_t, 12> kDcChromaVals = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
};

inline constexpr std::array<std::uint8_t, 16> kAcLumaBits = {
    0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125,
};
inline constexpr std::array<std::uint8_t, 162> kAcLumaVals = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12,
    0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08,
    0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16,
    0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
    0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98,
    0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
    0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4,
    0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea,
    0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

inline constexpr std::array<std::uint8_t, 16> kAcChromaBits = {
    0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119,
};
inline constexpr std::array<std::uint8_t, 162> kAcChromaVals = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21,
    0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91,
    0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34,
    0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38,
    0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
    0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78,
    0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
    0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
    0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2,
    0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9,
    0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

struct HuffCode {
    std::uint16_t code = 0;
    std::uint8_t bits = 0;
};

template <std::size_t N>
std::array<HuffCode, 256> build_huff_table(const std::array<std::uint8_t, 16>& bit_counts,
                                           const std::array<std::uint8_t, N>& vals) {
    std::array<HuffCode, 256> table{};
    std::uint32_t code = 0;
    std::size_t idx = 0;
    for (int len = 1; len <= 16; ++len) {
        const std::uint8_t count = bit_counts[static_cast<std::size_t>(len - 1)];
        for (std::uint8_t i = 0; i < count && idx < N; ++i, ++idx) {
            table[vals[idx]] = HuffCode{static_cast<std::uint16_t>(code), static_cast<std::uint8_t>(len)};
            ++code;
        }
        code <<= 1u;
    }
    return table;
}

class JpegBitWriter {
public:
    explicit JpegBitWriter(std::vector<std::uint8_t>& out) : out_(out) {}

    void put_bits(std::uint32_t value, int count) {
        if (count <= 0) return;
        const std::uint32_t mask = (count >= 32) ? 0xFFFFFFFFu : ((1u << static_cast<unsigned>(count)) - 1u);
        bit_buf_ = (bit_buf_ << static_cast<unsigned>(count)) | (value & mask);
        bit_len_ += count;
        while (bit_len_ >= 8) {
            bit_len_ -= 8;
            const std::uint8_t byte = static_cast<std::uint8_t>((bit_buf_ >> static_cast<unsigned>(bit_len_)) & 0xFFu);
            out_.push_back(byte);
            if (byte == 0xFFu) {
                out_.push_back(0x00u);
            }
        }
    }

    void flush() {
        if (bit_len_ > 0) {
            const int pad = 8 - bit_len_;
            put_bits((1u << static_cast<unsigned>(pad)) - 1u, pad);
        }
    }

private:
    std::vector<std::uint8_t>& out_;
    std::uint32_t bit_buf_ = 0;
    int bit_len_ = 0;
};

int jpeg_bit_category(int val) noexcept {
    int abs_v = val < 0 ? -val : val;
    int bits = 0;
    while (abs_v > 0) {
        ++bits;
        abs_v >>= 1;
    }
    return bits;
}

void write_be16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

template <std::size_t N>
void write_dht(std::vector<std::uint8_t>& out,
               std::uint8_t tc_th,
               const std::array<std::uint8_t, 16>& bits,
               const std::array<std::uint8_t, N>& vals) {
    out.push_back(0xFFu);
    out.push_back(0xC4u);
    write_be16(out, static_cast<std::uint16_t>(2 + 1 + 16 + N));
    out.push_back(tc_th);
    out.insert(out.end(), bits.begin(), bits.end());
    out.insert(out.end(), vals.begin(), vals.end());
}

void encode_8x8_block(const std::array<double, 64>& block,
                      const std::array<double, 64>& dct_cos,
                      const std::array<std::uint8_t, 64>& qtable,
                      const std::array<HuffCode, 256>& dc_huff,
                      const std::array<HuffCode, 256>& ac_huff,
                      int& prev_dc,
                      JpegBitWriter& bw) {
    // 可分离 2D 8x8 FDCT：T = C * B, D = T * C^T
    std::array<double, 64> tmp{};
    for (int u = 0; u < 8; ++u) {
        for (int c = 0; c < 8; ++c) {
            double sum = 0.0;
            for (int r = 0; r < 8; ++r) {
                sum += dct_cos[static_cast<std::size_t>(u * 8 + r)] * block[static_cast<std::size_t>(r * 8 + c)];
            }
            tmp[static_cast<std::size_t>(u * 8 + c)] = sum;
        }
    }
    std::array<int, 64> qzz{};
    for (int k = 0; k < 64; ++k) {
        const int nat = static_cast<int>(kJpegZigZag[static_cast<std::size_t>(k)]);
        const int u = nat / 8;
        const int v = nat % 8;
        double sum = 0.0;
        for (int c = 0; c < 8; ++c) {
            sum += tmp[static_cast<std::size_t>(u * 8 + c)] * dct_cos[static_cast<std::size_t>(v * 8 + c)];
        }
        const double q = static_cast<double>(qtable[static_cast<std::size_t>(nat)]);
        qzz[static_cast<std::size_t>(k)] = static_cast<int>(std::lround(sum / q));
    }

    // DC 差分编码
    const int dc = std::clamp(qzz[0], -2047, 2047);
    const int diff = std::clamp(dc - prev_dc, -2047, 2047);
    prev_dc = dc;
    const int dc_cat = std::min(11, jpeg_bit_category(diff));
    const HuffCode dc_code = dc_huff[static_cast<std::size_t>(dc_cat)];
    bw.put_bits(dc_code.code, dc_code.bits);
    if (dc_cat > 0) {
        const std::uint32_t amp = (diff > 0)
                                      ? static_cast<std::uint32_t>(diff)
                                      : static_cast<std::uint32_t>(diff + ((1 << dc_cat) - 1));
        bw.put_bits(amp, dc_cat);
    }

    // AC 游程编码
    int last_nonzero = 63;
    while (last_nonzero > 0 && qzz[static_cast<std::size_t>(last_nonzero)] == 0) {
        --last_nonzero;
    }
    if (last_nonzero == 0) {
        const HuffCode eob = ac_huff[0x00u];
        bw.put_bits(eob.code, eob.bits);
        return;
    }
    int zero_run = 0;
    for (int k = 1; k <= last_nonzero; ++k) {
        const int ac = std::clamp(qzz[static_cast<std::size_t>(k)], -1023, 1023);
        if (ac == 0) {
            ++zero_run;
            if (zero_run == 16) {
                const HuffCode zrl = ac_huff[0xF0u];
                bw.put_bits(zrl.code, zrl.bits);
                zero_run = 0;
            }
            continue;
        }
        const int ac_cat = std::min(10, jpeg_bit_category(ac));
        const std::uint8_t sym = static_cast<std::uint8_t>((zero_run << 4) | ac_cat);
        const HuffCode ac_code = ac_huff[sym];
        bw.put_bits(ac_code.code, ac_code.bits);
        const std::uint32_t amp = (ac > 0)
                                      ? static_cast<std::uint32_t>(ac)
                                      : static_cast<std::uint32_t>(ac + ((1 << ac_cat) - 1));
        bw.put_bits(amp, ac_cat);
        zero_run = 0;
    }
    if (last_nonzero < 63) {
        const HuffCode eob = ac_huff[0x00u];
        bw.put_bits(eob.code, eob.bits);
    }
}

bool is_numeric_or_ratio_only(std::string_view text) {
    if (text.empty()) return true;
    bool has_non_digit = false;
    for (unsigned char c : text) {
        if (std::isdigit(c) || c == '/' || c == ':' || c == '.' || c == '%' || c == ' ' || c == '-') {
            continue;
        }
        has_non_digit = true;
        break;
    }
    return !has_non_digit;
}

bool contains_plain_nine_digit_uid(std::string_view text) {
    int run = 0;
    for (unsigned char c : text) {
        if (std::isdigit(c)) {
            if (++run >= 9) return true;
        } else {
            run = 0;
        }
    }
    return false;
}

JsonValue review_crop_to_json(const AlbumReviewCrop& crop) {
    JsonValue obj = JsonValue::object();
    obj.set("tab", crop.tab);
    obj.set("raw_text", crop.raw_text);
    if (!crop.suggested_name.empty()) {
        obj.set("suggested_name", crop.suggested_name);
    }
    obj.set("guessed", crop.guessed);
    obj.set("low_confidence", crop.low_confidence);
    obj.set("has_max", crop.has_max_badge);
    obj.set("width", static_cast<double>(crop.width));
    obj.set("height", static_cast<double>(crop.height));
    obj.set("jpeg_base64", crop.jpeg_base64);
    return obj;
}

struct AlbumMatchOutcome {
    std::string canonical_name;
    bool guessed = false;
};

bool is_exact_species_match(const HarvestCatalog& catalog,
                            std::string_view raw_text,
                            std::string_view kind_hint,
                            std::string& out_name) {
    const std::string norm = fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(raw_text));
    if (norm.empty() || is_album_ui_stopword(norm)) return false;

    std::string cross_exact;
    for (const auto& sp : catalog.all()) {
        auto matches_exact = [&](std::string_view v) {
            return !v.empty() && fold_trad_to_simp_cjk(HarvestCatalog::normalize_lookup_text(v)) == norm;
        };
        bool hit = matches_exact(sp.name) || matches_exact(sp.name_tw) || matches_exact(sp.name_en);
        if (!hit) {
            for (const auto& al : sp.aliases) {
                if (matches_exact(al)) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            if (kind_hint.empty() || sp.kind == kind_hint) {
                out_name = sp.name;
                return true;
            }
            if (cross_exact.empty()) cross_exact = sp.name;
        }
    }
    if (!cross_exact.empty()) {
        out_name = std::move(cross_exact);
        return true;
    }
    return false;
}

// 区分精确/繁简/确定别名命中（guessed=false）与 1 字编辑距离或模糊回退命中（guessed=true）
AlbumMatchOutcome resolve_album_species_with_guess(const HarvestCatalog& catalog,
                                                   std::string_view raw_text,
                                                   std::string_view normalized_text,
                                                   std::string_view kind_hint) {
    std::string exact_name;
    if (is_exact_species_match(catalog, normalized_text, kind_hint, exact_name)) {
        return AlbumMatchOutcome{std::move(exact_name), /*guessed=*/false};
    }
    if (normalized_text != raw_text && is_exact_species_match(catalog, raw_text, kind_hint, exact_name)) {
        return AlbumMatchOutcome{std::move(exact_name), /*guessed=*/false};
    }
    std::string fuzzy = match_album_species(catalog, normalized_text, kind_hint);
    if (fuzzy.empty() && normalized_text != raw_text) {
        fuzzy = match_album_species(catalog, raw_text, kind_hint);
    }
    if (!fuzzy.empty()) {
        return AlbumMatchOutcome{std::move(fuzzy), /*guessed=*/true};
    }
    return {};
}

// 从顶栏 OCR 命中解析唯一合法的「collected/total」比例；出现多组不同比例时视为歧义并拒绝解析
bool parse_unique_header_ratio(const std::vector<OcrHit>& hits, int& out_collected, int& out_total) {
    std::string joined;
    for (const auto& h : hits) {
        if (h.text.empty()) continue;
        if (!joined.empty()) joined.push_back(' ');
        joined += h.text;
    }
    if (joined.empty()) return false;

    std::vector<std::pair<int, int>> pairs;
    std::size_t i = 0;
    const std::size_t n = joined.size();
    while (i < n) {
        if (!std::isdigit(static_cast<unsigned char>(joined[i]))) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < n && std::isdigit(static_cast<unsigned char>(joined[j]))) ++j;
        std::size_t k = j;
        while (k < n && common::is_ascii_space(static_cast<unsigned char>(joined[k]))) ++k;
        if (k < n && joined[k] == '/') {
            ++k;
            while (k < n && common::is_ascii_space(static_cast<unsigned char>(joined[k]))) ++k;
            const std::size_t rhs_start = k;
            while (k < n && std::isdigit(static_cast<unsigned char>(joined[k]))) ++k;
            if (k > rhs_start) {
                const auto lhs = common::parse_int(std::string_view(joined).substr(i, j - i));
                const auto rhs = common::parse_int(std::string_view(joined).substr(rhs_start, k - rhs_start));
                if (lhs.has_value() && rhs.has_value() && *rhs > 0 && *lhs >= 0 && *lhs <= *rhs) {
                    pairs.emplace_back(*lhs, *rhs);
                }
                i = k;
                continue;
            }
        }
        i = j;
    }
    if (pairs.size() != 1) return false;
    out_collected = pairs[0].first;
    out_total = pairs[0].second;
    return true;
}

// 会话内右下角 UID 确权跟踪器（对齐上游 PR #1683 _look_at_account）：
// 仅在内存内比对严格 9 位 UID，绝不输出明文 UID；需两帧独立观测完全一致才置 account_certain=true。
// 一旦检测到同对或跨页签 UID 冲突，conflict_ 粘滞置 true，本轮永久禁止确权并清空 account_hash_。
class AccountUidTracker {
public:
    void observe_pair(TaskContext& ctx, const ImageView& primary, const ImageView& secondary) {
        if (conflict_) return;
        const auto uid1 = read_uid(ctx, primary);
        const auto uid2 = !secondary.empty() ? read_uid(ctx, secondary) : std::nullopt;
        if (!uid1.has_value() && !uid2.has_value()) return;

        if (uid1.has_value() && uid2.has_value() && *uid1 != *uid2) {
            mark_conflict();
            return;
        }
        if (!candidate_uid_.empty()) {
            if ((uid1.has_value() && *uid1 != candidate_uid_) ||
                (uid2.has_value() && *uid2 != candidate_uid_)) {
                mark_conflict();
                return;
            }
            certain_ = true;
            compute_account_hash(ctx);
            return;
        }

        if (uid1.has_value() && uid2.has_value()) {
            candidate_uid_ = *uid1;
            certain_ = true;
            compute_account_hash(ctx);
        } else {
            candidate_uid_ = uid1.has_value() ? *uid1 : *uid2;
        }
    }

    bool certain() const noexcept { return !conflict_ && certain_; }
    const std::string& account_hash() const noexcept { return account_hash_; }

private:
    void mark_conflict() noexcept {
        conflict_ = true;
        certain_ = false;
        account_hash_.clear();
    }

    void compute_account_hash(TaskContext& ctx) {
        if (conflict_ || !certain_ || candidate_uid_.empty() || !account_hash_.empty()) {
            return;
        }
        const std::filesystem::path salt_path = AccountUidReader::resolve_salt_path(ctx.debug_root);
        if (salt_path.empty()) {
            return;
        }
        const std::string salt = AccountUidReader::load_or_create_local_salt(salt_path);
        if (salt.empty()) {
            return;
        }
        const std::string hashed = AccountUidReader::hash_uid_with_salt(candidate_uid_, salt);
        if (!hashed.empty() && hashed != "unrecognized") {
            account_hash_ = hashed;
        }
    }

    static std::optional<std::string> read_uid(TaskContext& ctx, const ImageView& fv) {
        if (fv.empty() || ctx.ocr == nullptr || ctx.mapper == nullptr || ctx.should_stop()) {
            return std::nullopt;
        }
        const Rect roi = AccountUidReader::uid_ocr_roi(*ctx.mapper);
        if (roi.empty()) return std::nullopt;
        const auto hits = ctx.ocr->recognize(fv, roi);
        std::vector<std::pair<int, std::string>> ordered;
        for (const auto& h : hits) {
            if (h.text.empty() || h.score < AccountUidReader::kMinOcrScore) continue;
            ordered.emplace_back(h.box.x, h.text);
        }
        if (ordered.empty()) return std::nullopt;
        std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
            return a.first < b.first;
        });
        std::vector<std::string> texts;
        texts.reserve(ordered.size());
        for (const auto& item : ordered) {
            texts.push_back(item.second);
        }
        return AccountUidReader::extract_uid_from_texts(texts);
    }

    std::string candidate_uid_;
    std::string account_hash_;
    bool certain_ = false;
    bool conflict_ = false;
};

void emit_album_category_done_with_telemetry(TaskContext& ctx,
                                             std::string_view major,
                                             std::string_view sub_name,
                                             int collected,
                                             int total,
                                             const std::vector<std::string>& unlocked_names,
                                             bool overwrite,
                                             bool guessed,
                                             bool account_certain,
                                             std::string_view account_hash) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_category_done"));
    obj.set("major", std::string(major));
    obj.set("sub", std::string(sub_name));
    obj.set("collected", static_cast<double>(collected));
    obj.set("total", static_cast<double>(total));
    obj.set("names", join_delim(unlocked_names, '|'));
    obj.set("overwrite", overwrite);
    obj.set("guessed", guessed);
    obj.set("account_certain", account_certain);
    if (!account_hash.empty()) {
        obj.set("account_hash", std::string(account_hash));
    }
    ctx.emit_metric_json(obj);
}

void emit_album_done_with_telemetry(
    TaskContext& ctx,
    const std::vector<std::string>& all_names,
    const std::vector<std::string>& radiant_species,
    const std::vector<std::string>& scanned_categories,
    const std::vector<std::string>& skipped_categories,
    const std::vector<std::string>& unmatched_names,
    const std::vector<AlbumReviewCrop>& unmatched_crops,
    bool overwrite,
    bool account_certain,
    std::string_view account_hash,
    const std::unordered_map<std::string, AlbumTabTelemetry>& tab_telemetry) {
    if (!ctx.log) return;
    JsonValue obj = JsonValue::object();
    obj.set("phase", std::string("album_sync_done"));
    obj.set("names", join_delim(all_names, '|'));
    obj.set("categories", join_delim(scanned_categories, ','));
    obj.set("skipped", join_delim(skipped_categories, ','));
    obj.set("unmatched", join_delim(unmatched_names, '|'));
    obj.set("overwrite", overwrite);
    obj.set("total_matched", static_cast<double>(all_names.size()));
    obj.set("account_certain", account_certain);
    if (!account_hash.empty()) {
        obj.set("account_hash", std::string(account_hash));
    }

    JsonValue radiant_arr = JsonValue::array();
    for (const auto& r : radiant_species) {
        radiant_arr.push_back(r);
    }
    obj.set("radiant_species", std::move(radiant_arr));

    JsonValue crops_arr = JsonValue::array();
    for (const auto& crop : unmatched_crops) {
        if (!crop.jpeg_base64.empty()) {
            crops_arr.push_back(review_crop_to_json(crop));
        }
    }
    if (!crops_arr.as_array().empty()) {
        obj.set("unmatched_crops", std::move(crops_arr));
    }

    bool any_guessed = false;
    bool all_have_total = !scanned_categories.empty();
    int sum_total = 0;
    JsonValue tabs_obj = JsonValue::object();
    for (const auto& cat : scanned_categories) {
        const auto it = tab_telemetry.find(cat);
        if (it == tab_telemetry.end()) {
            all_have_total = false;
            continue;
        }
        const auto& t = it->second;
        any_guessed = any_guessed || t.guessed;
        if (t.total >= 0) {
            sum_total += t.total;
        } else {
            all_have_total = false;
        }
        JsonValue tab_json = JsonValue::object();
        if (t.count >= 0) {
            tab_json.set("count", static_cast<double>(t.count));
        }
        if (t.total >= 0) {
            tab_json.set("total", static_cast<double>(t.total));
        }
        tab_json.set("guessed", t.guessed);
        JsonValue names_arr = JsonValue::array();
        for (const auto& n : t.names) {
            names_arr.push_back(n);
        }
        tab_json.set("names", std::move(names_arr));
        JsonValue tab_radiant_arr = JsonValue::array();
        for (const auto& rn : t.radiant_names) {
            tab_radiant_arr.push_back(rn);
        }
        if (!tab_radiant_arr.as_array().empty()) {
            tab_json.set("radiant_species", std::move(tab_radiant_arr));
        }
        if (!t.unmatched_crops.empty()) {
            tab_json.set("unmatched_crop_count", static_cast<double>(t.unmatched_crops.size()));
        }
        tabs_obj.set(cat, std::move(tab_json));
    }
    obj.set("guessed", any_guessed);
    if (all_have_total) {
        obj.set("total", static_cast<double>(sum_total));
    }
    if (!tabs_obj.as_object().empty()) {
        obj.set("tabs", std::move(tabs_obj));
    }
    ctx.emit_metric_json(obj);
}

Point album_category_tab_point_legacy_top(const CoordMapper& mapper, std::string_view category) {
    // PC 端顶部横排大类标签回退：水生(582, 44) / 陆地(640, 44) / 海岸(696, 44)
    double dx = 0.0;
    if (category == "fish") dx = -58.0;
    else if (category == "shore") dx = 56.0;
    return mapper.map_point(PointSpec{Anchor::TopCenter, dx, 44.0});
}

bool is_major_album_page(TaskContext& ctx, const AlbumSyncProfile& ap, const ImageView& fv, std::string_view major) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect sub_header_roi = album_sub_header_roi(*ctx.mapper);
    if (major == "creature") {
        if (detail::find_ocr_roi(ctx, fv, sub_header_roi, {"生物", "水生生物", "陆地生物", "海岸生物"}).has_value()) {
            return true;
        }
        const Rect tabs_roi = ctx.mapper->map_roi(RoiSpec{Anchor::TopCenter, -120.0, 15.0, 240.0, 60.0})
                                  .clamped(fv.width(), fv.height());
        return routine::find_ocr_roi_vec(ctx, fv, tabs_roi, ap.creature_tabs).has_value();
    }
    const char* kw = major_header_keyword(major);
    if (!kw || *kw == '\0') return false;
    if (major == "clothing") {
        return detail::find_ocr_roi(ctx, fv, sub_header_roi, {"服饰", "服飾"}).has_value();
    }
    if (major == "misc") {
        return detail::find_ocr_roi(ctx, fv, sub_header_roi, {"杂物", "雜物"}).has_value();
    }
    return detail::find_ocr_roi(ctx, fv, sub_header_roi, {kw}).has_value();
}

bool is_any_major_album_page(TaskContext& ctx, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect sub_header_roi = album_sub_header_roi(*ctx.mapper);
    return detail::find_ocr_roi(ctx, fv, sub_header_roi,
                                {"生物", "水生生物", "陆地生物", "海岸生物",
                                 "植物", "家具", "服饰", "服飾", "菜肴", "杂物", "雜物"})
        .has_value();
}

bool is_album_hub_header(TaskContext& ctx, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect hub_hdr_roi = detail::map_720(*ctx.mapper, 20, 15, 240, 75);
    return detail::find_ocr_roi(ctx, fv, hub_hdr_roi, {"万象收藏", "萬象收藏"}).has_value();
}

bool is_album_hub_page(TaskContext& ctx, const AlbumSyncProfile& ap, const ImageView& fv) {
    if (fv.empty() || !ctx.ocr || !ctx.mapper) return false;
    const Rect full_roi{0, 0, fv.width(), fv.height()};
    const auto hits = ctx.ocr->recognize(fv, full_roi);
    int matched_majors = 0;
    for (const auto& kw : ap.major_keywords) {
        if (kw.empty()) continue;
        for (const auto& h : hits) {
            if (h.text.find(kw) != std::string::npos) {
                ++matched_majors;
                break;
            }
        }
    }
    return matched_majors >= 2;
}

bool wait_for_major_album_page(TaskContext& ctx, const AlbumSyncProfile& ap, std::string_view major,
                               int attempts = 3, double interval_s = 0.50) {
    for (int i = 0; i < attempts && !ctx.should_stop(); ++i) {
        if (i > 0) ctx.clock->sleep_s(interval_s);
        auto verify = ctx.frames->capture();
        if (verify.ok() && !verify.value.empty() && is_major_album_page(ctx, ap, verify.value.view(), major)) {
            return true;
        }
    }
    return false;
}

bool enter_major_from_hub(TaskContext& ctx, const AlbumSyncProfile& ap, const ImageView& hub_fv, std::string_view major) {
    const char* kw = major_header_keyword(major);
    if (!kw || *kw == '\0') return false;
    const Rect full_roi{0, 0, hub_fv.width(), hub_fv.height()};
    std::optional<OcrHit> hit;
    if (major == "clothing") {
        hit = detail::find_ocr_roi(ctx, hub_fv, full_roi, {kw, "服飾"});
    } else if (major == "misc") {
        hit = detail::find_ocr_roi(ctx, hub_fv, full_roi, {kw, "雜物"});
    } else {
        hit = detail::find_ocr_roi(ctx, hub_fv, full_roi, {kw});
    }
    const Point pt = (hit.has_value() && !hit->box.empty())
                         ? hit->box.center()
                         : album_major_card_point(*ctx.mapper, major);
    (void)ctx.touch->click(pt.x, pt.y);
    ctx.clock->sleep_s(0.85);
    return wait_for_major_album_page(ctx, ap, major, 3, 0.45);
}

bool return_to_album_hub(TaskContext& ctx, const AlbumSyncProfile& ap) {
    const Point back_pt = album_back_button_point(*ctx.mapper);
    for (int attempt = 0; attempt < 2 && !ctx.should_stop(); ++attempt) {
        (void)ctx.touch->click(back_pt.x, back_pt.y);
        ctx.clock->sleep_s(0.75);
        auto cap = ctx.frames->capture();
        if (cap.ok() && !cap.value.empty() &&
            (is_album_hub_header(ctx, cap.value.view()) || is_album_hub_page(ctx, ap, cap.value.view()))) {
            return true;
        }
    }
    return false;
}

// 入口确认与自动导航：已在目标大类页直接放行；在其它大类页先点返回回主桌；在主桌点目标卡片；否则开手机进万象收藏。
bool ensure_major_album_page(TaskContext& ctx, const AlbumSyncProfile& ap, std::string_view major) {
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return false;
    if (is_major_album_page(ctx, ap, cap.value.view(), major)) return true;

    if (is_any_major_album_page(ctx, cap.value.view())) {
        if (return_to_album_hub(ctx, ap)) {
            auto hc = ctx.frames->capture();
            if (hc.ok() && !hc.value.empty() && enter_major_from_hub(ctx, ap, hc.value.view(), major)) {
                return true;
            }
        }
    } else if (is_album_hub_page(ctx, ap, cap.value.view())) {
        if (enter_major_from_hub(ctx, ap, cap.value.view(), major)) return true;
    }

    if (major == "creature") {
        const Rect home_creature_roi = ctx.mapper->map_roi(RoiSpec{Anchor::Center, -180.0, 80.0, 360.0, 160.0})
                                           .clamped(ctx.mapper->frame_width(), ctx.mapper->frame_height());
        if (const auto hit = detail::find_ocr_roi(ctx, cap.value.view(), home_creature_roi, {"生物"}); hit.has_value()) {
            const Point pt = !hit->box.empty() ? hit->box.center() : album_creature_card_point(*ctx.mapper);
            (void)ctx.touch->click(pt.x, pt.y);
            ctx.clock->sleep_s(0.85);
            if (wait_for_major_album_page(ctx, ap, major, 3, 0.45)) return true;
        }
    }

    if (detail::open_phone_menu(ctx)) {
        auto pc = ctx.frames->capture();
        if (pc.ok() && !pc.value.empty()) {
            const auto app = detail::find_ocr_roi(ctx, pc.value.view(), ctx.mapper->roi("phone_apps"), {"万象收藏"});
            if (app.has_value()) {
                const Point app_pt = !app->box.empty() ? app->box.center() : album_major_card_point(*ctx.mapper, major);
                (void)ctx.touch->click(app_pt.x, app_pt.y);
                ctx.clock->sleep_s(1.05);
                auto home_cap = ctx.frames->capture();
                if (home_cap.ok() && !home_cap.value.empty()) {
                    if (is_major_album_page(ctx, ap, home_cap.value.view(), major)) return true;
                    return enter_major_from_hub(ctx, ap, home_cap.value.view(), major);
                }
            }
        }
    }
    return false;
}

bool select_creature_sub_category(TaskContext& ctx,
                                  std::string_view cat,
                                  AlbumSyncResult& res,
                                  SubHeaderInfo* out_header = nullptr,
                                  Image* out_frame = nullptr) {
    const char* kw = creature_sub_header_keyword(cat);
    const Rect header_roi = album_sub_header_roi(*ctx.mapper);
    const Rect wide_header_roi = detail::map_720(*ctx.mapper, 70, 15, 760, 75);

    auto check_active = [&]() -> bool {
        if (out_header != nullptr) {
            out_header->collected = -1;
            out_header->total = -1;
        }
        if (!kw || *kw == '\0') return true;
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) return false;
        const auto hdr_hits = ctx.ocr->recognize(fc.value.view(), header_roi);
        bool matched = false;
        for (const auto& h : hdr_hits) {
            if (h.text.find(kw) != std::string::npos) {
                matched = true;
                break;
            }
        }
        if (out_header != nullptr) {
            if (matched) {
                int parsed_c = -1;
                int parsed_t = -1;
                if (!parse_unique_header_ratio(hdr_hits, parsed_c, parsed_t)) {
                    const auto wide_hits = ctx.ocr->recognize(fc.value.view(), wide_header_roi);
                    (void)parse_unique_header_ratio(wide_hits, parsed_c, parsed_t);
                }
                if (parsed_t > 0) {
                    out_header->collected = parsed_c;
                    out_header->total = parsed_t;
                }
            } else {
                out_header->collected = -1;
                out_header->total = -1;
            }
        }
        if (out_frame != nullptr) {
            *out_frame = std::move(fc.value);
        }
        return matched;
    };

    const Point tab_pt = album_category_tab_point(*ctx.mapper, cat);
    (void)ctx.touch->click(tab_pt.x, tab_pt.y);
    ctx.clock->sleep_s(0.45);
    if (check_active()) return true;

    if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
        const auto grid_hits = ctx.ocr->recognize(fc.value.view(), album_grid_ocr_roi(*ctx.mapper));
        if (has_reward_popup_text(grid_hits)) {
            const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
            (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
            ++res.popups_dismissed;
            ctx.clock->sleep_s(0.35);
            (void)ctx.touch->click(tab_pt.x, tab_pt.y);
            ctx.clock->sleep_s(0.45);
            if (check_active()) return true;
        }
    }

    const Point legacy_pt = album_category_tab_point_legacy_top(*ctx.mapper, cat);
    (void)ctx.touch->click(legacy_pt.x, legacy_pt.y);
    ctx.clock->sleep_s(0.45);
    return check_active();
}

void scroll_category_to_top(TaskContext& ctx, const AlbumSyncProfile& ap) {
    const auto [from_pt, to_pt] = album_scroll_top_points(*ctx.mapper);
    Image prev;
    if (auto init = ctx.frames->capture(); init.ok() && !init.value.empty()) {
        prev = std::move(init.value);
    }
    for (int i = 0; i < ap.max_scroll_top_swipes && !ctx.should_stop(); ++i) {
        (void)ctx.touch->swipe(from_pt.x, from_pt.y, to_pt.x, to_pt.y, 220);
        ctx.clock->sleep_s(0.28);
        auto curr = ctx.frames->capture();
        if (!curr.ok() || curr.value.empty()) break;
        if (!prev.empty() && album_grid_frame_delta(prev.view(), curr.value.view()) < kStableDeltaThreshold) {
            break;
        }
        prev = std::move(curr.value);
    }
}

bool wait_until_grid_settled(TaskContext& ctx, const AlbumSyncProfile& ap, double initial_settle_s, int& current_speed) {
    ctx.clock->sleep_s(initial_settle_s);
    auto a = ctx.frames->capture();
    if (!a.ok() || a.value.empty()) return false;
    Image prev = std::move(a.value);
    for (int poll = 0; poll < ap.max_settle_polls && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(ap.settle_poll_s);
        auto b = ctx.frames->capture();
        if (!b.ok() || b.value.empty()) return false;
        const double delta = album_grid_frame_delta(prev.view(), b.value.view());
        if (delta < kStableDeltaThreshold) {
            return true;
        }
        prev = std::move(b.value);
    }
    if (current_speed > 0) {
        --current_speed;
    }
    return false;
}

struct SidebarCapsule {
    bool present = false;
    bool scrollable = false;
    int cx = 76;
    int y0 = 100;
    int y1 = 340;
};

SidebarCapsule detect_left_sidebar_capsule(const ImageView& fv, const CoordMapper& mapper) {
    SidebarCapsule cap{};
    if (fv.empty() || fv.channels() < 3) return cap;
    const double s = mapper.scale();
    const int x_start = std::clamp(static_cast<int>(std::lround(34.0 * s)), 0, fv.width() - 1);
    const int x_end = std::clamp(static_cast<int>(std::lround(116.0 * s)), x_start + 1, fv.width());
    const int y_start = std::clamp(static_cast<int>(std::lround(82.0 * s)), 0, fv.height() - 1);
    const int y_end = std::clamp(static_cast<int>(std::lround(620.0 * s)), y_start + 1, fv.height());

    int min_y = fv.height();
    int max_y = -1;
    long long sum_x = 0;
    int dark_rows = 0;
    for (int y = y_start; y < y_end; y += 2) {
        int row_dark = 0;
        int row_x_sum = 0;
        for (int x = x_start; x < x_end; x += 2) {
            const auto* p = fv.ptr(x, y);
            if (p[0] < 85 && p[1] < 85 && p[2] < 85) {
                ++row_dark;
                row_x_sum += x;
            }
        }
        if (row_dark >= std::max(6, static_cast<int>(std::lround(14.0 * s)))) {
            min_y = std::min(min_y, y);
            max_y = std::max(max_y, y);
            sum_x += row_x_sum / row_dark;
            ++dark_rows;
        }
    }
    if (dark_rows < 15 || max_y - min_y < static_cast<int>(std::lround(110.0 * s))) {
        return cap;
    }
    cap.present = true;
    cap.cx = static_cast<int>(sum_x / dark_rows);
    cap.y0 = min_y;
    cap.y1 = max_y;
    cap.scrollable = (max_y >= static_cast<int>(std::lround(500.0 * s)));
    return cap;
}

double sidebar_strip_delta(const ImageView& a, const ImageView& b, const SidebarCapsule& cap, const CoordMapper& mapper) {
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return 255.0;
    }
    const double s = mapper.scale();
    const int x0 = std::clamp(cap.cx - static_cast<int>(std::lround(32.0 * s)), 0, a.width() - 1);
    const int x1 = std::clamp(cap.cx + static_cast<int>(std::lround(32.0 * s)), x0 + 1, a.width());
    const int y0 = std::clamp(cap.y0, 0, a.height() - 1);
    const int y1 = std::clamp(cap.y1, y0 + 1, a.height());
    double sum = 0.0;
    int cnt = 0;
    for (int y = y0; y < y1; y += 4) {
        for (int x = x0; x < x1; x += 4) {
            const auto* p1 = a.ptr(x, y);
            const auto* p2 = b.ptr(x, y);
            sum += std::abs(static_cast<int>(p1[1]) - static_cast<int>(p2[1]));
            ++cnt;
        }
    }
    return cnt > 0 ? (sum / cnt) : 255.0;
}

bool scan_extended_sub_grid(TaskContext& ctx,
                            const AlbumSyncProfile& ap,
                            const AlbumSyncConfig& cfg,
                            NetworkReconnectGuard& net_guard,
                            std::string_view major,
                            const SubHeaderInfo& hdr,
                            const ImageView& secondary_uid_frame,
                            AccountUidTracker& uid_tracker,
                            int& current_speed,
                            AlbumSyncResult& res) {
    scroll_category_to_top(ctx, ap);
    std::unordered_set<std::string> sub_seen;
    std::vector<std::string> sub_unlocked;
    Image prev_frame;
    int stable_streak = 0;

    for (int page = 0; page < cfg.max_pages_per_category; ++page) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Action, "album_scan_page");
        if (ctx.should_stop()) {
            res.stopped = true;
            break;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) break;
        const ImageView fv = cap.value.view();
        if (const int net_rc = routine::check_network_result(
                ctx, net_guard, fv, res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
            net_rc < 0) {
            return false;
        } else if (net_rc > 0) {
            --page;
            continue;
        }
        const Rect grid_roi = album_grid_ocr_roi(*ctx.mapper);
        const auto hits = ctx.ocr->recognize(fv, grid_roi);

        if (has_reward_popup_text(hits)) {
            const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
            (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
            ++res.popups_dismissed;
            ctx.clock->sleep_s(0.35);
            continue;
        }

        for (const auto& h : hits) {
            if (h.text.empty() || h.score < ap.min_name_ocr_score) continue;
            if (!is_valid_generic_item_name(h.text)) continue;
            if (!h.box.empty() && !is_album_card_unlocked_color(fv, h.box, *ctx.mapper)) {
                continue;
            }
            const std::string name = fold_trad_to_simp_cjk(h.text);
            if (sub_seen.insert(name).second) {
                sub_unlocked.push_back(name);
            }
        }
        ++res.pages_scanned;

        if (!prev_frame.empty()) {
            const double delta = album_grid_frame_delta(prev_frame.view(), fv);
            if (delta < kStableDeltaThreshold) {
                ++stable_streak;
                if (stable_streak >= cfg.boundary_repeats) break;
            } else {
                stable_streak = 0;
            }
        }
        prev_frame = std::move(cap.value);

        if (page + 1 >= cfg.max_pages_per_category) {
            break;
        }
        const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(current_speed, 0, 3))];
        const auto [p_from, p_to] = album_swipe_down_points(*ctx.mapper, prof.swipe_dist_720);
        (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
        (void)wait_until_grid_settled(ctx, ap, prof.settle_s, current_speed);
    }

    if (!prev_frame.empty()) {
        uid_tracker.observe_pair(ctx, prev_frame.view(), secondary_uid_frame);
    }
    const int reported_collected = (hdr.collected >= 0) ? hdr.collected : static_cast<int>(sub_unlocked.size());
    const int reported_total = (hdr.total >= 0) ? hdr.total : reported_collected;
    const std::string resolved_sub = hdr.sub_name.empty() ? std::string(major) : hdr.sub_name;
    AlbumTabTelemetry sub_tel{};
    sub_tel.category = std::string(major) + "/" + resolved_sub;
    sub_tel.count = hdr.collected;
    sub_tel.total = hdr.total;
    sub_tel.guessed = false;
    sub_tel.names = sub_unlocked;
    res.tab_telemetry[sub_tel.category] = std::move(sub_tel);
    emit_album_category_done_with_telemetry(
        ctx, major, resolved_sub, reported_collected, reported_total,
        sub_unlocked, cfg.overwrite, /*guessed=*/false, uid_tracker.certain(), uid_tracker.account_hash());
    return true;
}

bool scan_extended_major_category(TaskContext& ctx,
                                  const AlbumSyncProfile& ap,
                                  const AlbumSyncConfig& cfg,
                                  NetworkReconnectGuard& net_guard,
                                  std::string_view major,
                                  AccountUidTracker& uid_tracker,
                                  int& current_speed,
                                  AlbumSyncResult& res) {
    auto init_cap = ctx.frames->capture();
    if (!init_cap.ok() || init_cap.value.empty()) return true;
    if (const int net_rc = routine::check_network_result(
            ctx, net_guard, init_cap.value.view(), res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
        net_rc < 0) {
        return false;
    } else if (net_rc > 0) {
        init_cap = ctx.frames->capture();
        if (!init_cap.ok() || init_cap.value.empty()) return true;
    }

    const double s = ctx.mapper->scale();
    const SidebarCapsule sidebar = detect_left_sidebar_capsule(init_cap.value.view(), *ctx.mapper);
    std::unordered_set<std::string> visited_subs;
    bool network_aborted = false;

    auto process_current_sub = [&](bool allow_unnamed_single) -> bool {
        auto fc = ctx.frames->capture();
        if (!fc.ok() || fc.value.empty()) return false;
        SubHeaderInfo hdr = read_album_sub_header(ctx, fc.value.view(), major);
        if (hdr.sub_name.empty()) {
            if (!allow_unnamed_single) {
                return false;
            }
            if (!visited_subs.insert("__single_page__").second) {
                return false;
            }
        } else if (!visited_subs.insert(hdr.sub_name).second) {
            return false;
        }
        if (is_set_overview_sub_category(hdr.sub_name)) {
            if (hdr.collected >= 0 && hdr.total >= 0) {
                emit_album_category_done_with_telemetry(
                    ctx, major, hdr.sub_name, hdr.collected, hdr.total,
                    {}, cfg.overwrite, /*guessed=*/false, uid_tracker.certain(), uid_tracker.account_hash());
            }
            return true;
        }
        if (!scan_extended_sub_grid(ctx, ap, cfg, net_guard, major, hdr,
                                    init_cap.value.view(), uid_tracker, current_speed, res)) {
            network_aborted = true;
            return false;
        }
        return true;
    };

    if (!sidebar.present) {
        (void)process_current_sub(/*allow_unnamed_single=*/true);
        return !network_aborted;
    }

    const int step_y = std::max(32, static_cast<int>(std::lround(48.0 * s)));
    const int first_y = sidebar.y0 + static_cast<int>(std::lround(36.0 * s));
    const int last_y = sidebar.y1 - static_cast<int>(std::lround(30.0 * s));

    auto build_slot_ys = [&](int start_y) {
        std::vector<int> ys;
        for (int y = start_y; y <= last_y; y += step_y) {
            ys.push_back(y);
        }
        if (ys.empty() || last_y - ys.back() >= static_cast<int>(std::lround(24.0 * s))) {
            ys.push_back(last_y);
        }
        return ys;
    };

    for (int y : build_slot_ys(first_y)) {
        if (ctx.should_stop() || network_aborted) break;
        (void)ctx.touch->click(sidebar.cx, y);
        ctx.clock->sleep_s(0.45);
        (void)process_current_sub(/*allow_unnamed_single=*/false);
    }

    if (sidebar.scrollable && !ctx.should_stop() && !network_aborted) {
        int sidebar_stuck = 0;
        for (int scroll_i = 0; scroll_i < ap.max_sidebar_scrolls && !ctx.should_stop() && !network_aborted; ++scroll_i) {
            auto before = ctx.frames->capture();
            if (!before.ok() || before.value.empty()) break;

            const int swipe_from_y = sidebar.y1 - static_cast<int>(std::lround(60.0 * s));
            const int swipe_to_y = std::max(sidebar.y0 + static_cast<int>(std::lround(70.0 * s)),
                                            swipe_from_y - static_cast<int>(std::lround(220.0 * s)));
            (void)ctx.touch->swipe(sidebar.cx, swipe_from_y, sidebar.cx, swipe_to_y, 650);
            ctx.clock->sleep_s(0.55);

            auto after = ctx.frames->capture();
            if (!after.ok() || after.value.empty()) break;
            const double delta = sidebar_strip_delta(before.value.view(), after.value.view(), sidebar, *ctx.mapper);
            if (delta < kSidebarDeltaThreshold) {
                PETIT_DBG_LOG(ctx, "[ALBUM] sidebar_low_delta scroll=" + std::to_string(scroll_i) +
                                       " streak=" + std::to_string(sidebar_stuck + 1));
                if (++sidebar_stuck >= 2) break;
                continue;
            }
            sidebar_stuck = 0;

            bool found_new = false;
            for (int y : build_slot_ys(first_y)) {
                if (ctx.should_stop() || network_aborted) break;
                (void)ctx.touch->click(sidebar.cx, y);
                ctx.clock->sleep_s(0.45);
                if (process_current_sub(/*allow_unnamed_single=*/false)) {
                    found_new = true;
                }
            }
            if (!found_new) {
                if (++sidebar_stuck >= 2) break;
            }
        }
    }
    return !network_aborted;
}

}  // namespace

AlbumCellAgreedResult reconcile_album_cell_observations(
    const std::vector<AlbumCellObservation>& observations) {
    AlbumCellAgreedResult out{};
    std::string agreed_name;
    bool has_exact_name = false;
    bool has_paired_max = false;

    for (const auto& obs : observations) {
        if (obs.low_confidence || obs.resolved_name.empty()) {
            // 缺失或低置信帧不提供名称信息，且其 MAX 徽标绝不得跨帧迁移给其他帧的名称。
            continue;
        }
        if (agreed_name.empty()) {
            agreed_name = obs.resolved_name;
        } else if (agreed_name != obs.resolved_name) {
            // PR #1939：多视图名称冲突严格置未知，严禁少数服从多数。
            out.name.clear();
            out.conflict = true;
            out.radiant_max = false;
            out.guessed = false;
            return out;
        }
        if (!obs.guessed) {
            has_exact_name = true;
            if (obs.has_max_badge) {
                has_paired_max = true;
            }
        }
    }

    out.name = std::move(agreed_name);
    out.guessed = !out.name.empty() && !has_exact_name;
    out.radiant_max = !out.name.empty() && has_paired_max;
    return out;
}

bool is_album_creature_radiant_max(const ImageView& frame_bgr,
                                   const Rect& text_box,
                                   const CoordMapper& mapper) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || text_box.empty()) {
        return false;
    }
    const double s = mapper.scale();
    const int cx = text_box.x + text_box.w / 2;
    const int half_w = std::max(36, static_cast<int>(std::lround(58.0 * s)));
    // 顶部橙色标题栏覆盖 y < 106*s，采样窗口严禁越界串色
    const int header_floor_y = std::clamp(static_cast<int>(std::lround(106.0 * s)), 0, frame_bgr.height() - 1);
    const int raw_y0 = text_box.y - static_cast<int>(std::lround(44.0 * s));
    const int y0 = std::clamp(std::max(raw_y0, header_floor_y), 0, frame_bgr.height() - 1);
    const int raw_y1 = text_box.y - static_cast<int>(std::lround(3.0 * s));
    const int y1 = std::clamp(raw_y1, y0, frame_bgr.height());
    const int x0 = std::clamp(cx - half_w, 0, frame_bgr.width() - 1);
    const int x1 = std::clamp(cx + half_w, x0 + 1, frame_bgr.width());
    const int rw = x1 - x0;
    const int rh = y1 - y0;
    if (rw < 24 || rh < 10) {
        return false;
    }

    Image brown_mask(rw, rh, PixelFormat::Gray8, 0);
    Image gold_mask(rw, rh, PixelFormat::Gray8, 0);
    int brown_total = 0;

    for (int y = 0; y < rh; ++y) {
        for (int x = 0; x < rw; ++x) {
            const auto* p = frame_bgr.ptr(x0 + x, y0 + y);
            const std::uint8_t b = p[0];
            const std::uint8_t g = p[1];
            const std::uint8_t r = p[2];
            std::uint8_t h = 0;
            std::uint8_t sat = 0;
            std::uint8_t val = 0;
            bgr_to_hsv_pixel(b, g, r, h, sat, val);

            // 棕色笔刷：暖棕暗色调（排除高亮金色底盘 V>155 与灰白背景 S<55）
            if (h >= 4 && h <= 28 && sat >= 55 && val >= 28 && val <= 150 &&
                r > g && static_cast<int>(r) >= static_cast<int>(b) + 18) {
                brown_mask.row(y)[x] = 255;
                ++brown_total;
            }
            // 金字 MAX：高亮饱和金黄色
            if (h >= 14 && h <= 34 && sat >= 95 && val >= 165 &&
                r >= 180 && g >= 135 && static_cast<int>(r) >= static_cast<int>(b) + 55) {
                gold_mask.row(y)[x] = 255;
            }
        }
    }

    if (brown_total < std::max(24, (rw * rh) / 25)) {
        return false;
    }

    // 仅由棕色笔刷本身连通桥接形成候选笔刷条（绝不与金字合并，防止金色底盘连通渗入）
    const Image kernel = make_rect_kernel(5, 3);
    const Image bridged = dilate_binary(brown_mask.view(), kernel.view(), 1);
    const auto comps = connected_components(bridged.view());

    const int min_brush_w = std::max(18, static_cast<int>(std::lround(24.0 * s)));
    const int min_brush_h = std::max(6, static_cast<int>(std::lround(8.0 * s)));
    Rect best_rect{};
    int best_brown_in_rect = 0;
    for (const auto& c : comps) {
        if (c.w < min_brush_w || c.h < min_brush_h) continue;
        if (static_cast<double>(c.w) < static_cast<double>(c.h) * 1.35) continue;
        const Rect candidate = Rect{c.x, c.y, c.w, c.h}.clamped(rw, rh);
        if (candidate.empty()) continue;
        const int brown_in = count_nonzero(brown_mask.view(), candidate);
        if (brown_in < std::max(20, (candidate.w * candidate.h) / 6)) continue;
        if (brown_in > best_brown_in_rect) {
            best_brown_in_rect = brown_in;
            best_rect = candidate;
        }
    }
    if (best_rect.empty()) {
        return false;
    }

    // 计算棕色笔刷逐行左右边界与逐列上下边界，仅统计严格被棕色笔刷包围的内部金字像素
    const int bx0 = best_rect.x;
    const int by0 = best_rect.y;
    const int bw = best_rect.w;
    const int bh = best_rect.h;

    std::vector<int> row_left(static_cast<std::size_t>(bh), -1);
    std::vector<int> row_right(static_cast<std::size_t>(bh), -1);
    std::vector<int> col_top(static_cast<std::size_t>(bw), -1);
    std::vector<int> col_bot(static_cast<std::size_t>(bw), -1);

    for (int ry = 0; ry < bh; ++ry) {
        const auto* brow = brown_mask.row(by0 + ry);
        for (int rx = 0; rx < bw; ++rx) {
            if (brow[bx0 + rx] != 0) {
                if (row_left[static_cast<std::size_t>(ry)] < 0) {
                    row_left[static_cast<std::size_t>(ry)] = rx;
                }
                row_right[static_cast<std::size_t>(ry)] = rx;
                if (col_top[static_cast<std::size_t>(rx)] < 0) {
                    col_top[static_cast<std::size_t>(rx)] = ry;
                }
                col_bot[static_cast<std::size_t>(rx)] = ry;
            }
        }
    }

    int enclosed_area = 0;
    int enclosed_gold = 0;
    int gx0 = bw;
    int gx1 = -1;
    int gy0 = bh;
    int gy1 = -1;
    Image enclosed_gold_mask(bw, bh, PixelFormat::Gray8, 0);

    for (int ry = 0; ry < bh; ++ry) {
        const int rl = row_left[static_cast<std::size_t>(ry)];
        const int rr = row_right[static_cast<std::size_t>(ry)];
        if (rl < 0 || rr - rl < 6) continue;
        const auto* grow = gold_mask.row(by0 + ry);
        for (int rx = rl + 1; rx < rr; ++rx) {
            const int ct = col_top[static_cast<std::size_t>(rx)];
            const int cb = col_bot[static_cast<std::size_t>(rx)];
            if (ct < 0 || ry < ct || ry > cb) continue;
            ++enclosed_area;
            if (grow[bx0 + rx] != 0) {
                ++enclosed_gold;
                enclosed_gold_mask.row(ry)[rx] = 255;
                gx0 = std::min(gx0, rx);
                gx1 = std::max(gx1, rx);
                gy0 = std::min(gy0, ry);
                gy1 = std::max(gy1, ry);
            }
        }
    }

    const int min_gold_px = std::max(12, static_cast<int>(std::lround(14.0 * s * s)));
    if (enclosed_area < 30 || enclosed_gold < min_gold_px || gx1 < gx0 || gy1 < gy0) {
        return false;
    }

    const double gold_ratio = static_cast<double>(enclosed_gold) / static_cast<double>(enclosed_area);
    if (gold_ratio < 0.06 || gold_ratio > 0.78) {
        return false;
    }

    const int gw = gx1 - gx0 + 1;
    const int gh = gy1 - gy0 + 1;
    const int min_gw = std::max(10, static_cast<int>(std::lround(14.0 * s)));
    const int min_gh = std::max(4, static_cast<int>(std::lround(5.0 * s)));
    if (gw < min_gw || gh < min_gh) {
        return false;
    }
    if (static_cast<double>(gw) < static_cast<double>(gh) * 1.15) {
        return false;
    }

    int active_cols = 0;
    int brown_inside_glyph_box = 0;
    for (int rx = gx0; rx <= gx1; ++rx) {
        bool col_has_gold = false;
        for (int ry = gy0; ry <= gy1; ++ry) {
            if (enclosed_gold_mask.row(ry)[rx] != 0) {
                col_has_gold = true;
            }
            if (brown_mask.row(by0 + ry)[bx0 + rx] != 0) {
                ++brown_inside_glyph_box;
            }
        }
        if (col_has_gold) ++active_cols;
    }
    if (static_cast<double>(active_cols) / static_cast<double>(gw) < 0.45) {
        return false;
    }

    // 区分多字母字形 MAX 与实心金色横条：字形包围盒内必有棕色镂空间隙或多连通笔画
    const auto gold_comps = connected_components(enclosed_gold_mask.view());
    const bool has_letter_gaps = brown_inside_glyph_box >= std::max(4, (gw * gh) / 8);
    if (gold_comps.size() < 2 && !has_letter_gaps) {
        return false;
    }
    return true;
}

bool validate_album_jpeg_bytes(const std::vector<std::uint8_t>& bytes) noexcept {
    if (bytes.size() < 16u || bytes.size() > kAlbumCropMaxBytes) {
        return false;
    }
    if (bytes[0] != 0xFFu || bytes[1] != 0xD8u || bytes[2] != 0xFFu) {
        return false;
    }
    if (bytes[bytes.size() - 2] != 0xFFu || bytes[bytes.size() - 1] != 0xD9u) {
        return false;
    }
    return true;
}

std::vector<std::uint8_t> encode_bgr_to_baseline_jpeg(const ImageView& bgr, int quality) {
    if (bgr.empty() || bgr.channels() < 3 || bgr.width() <= 0 || bgr.height() <= 0 ||
        bgr.width() > 65535 || bgr.height() > 65535) {
        return {};
    }
    const int q = std::clamp(quality, 20, 95);
    const int scale = (q < 50) ? (5000 / q) : (200 - 2 * q);

    std::array<std::uint8_t, 64> q_luma{};
    std::array<std::uint8_t, 64> q_chroma{};
    for (std::size_t i = 0; i < 64; ++i) {
        const int yv = (static_cast<int>(kStdLumaQuant[i]) * scale + 50) / 100;
        const int cv = (static_cast<int>(kStdChromaQuant[i]) * scale + 50) / 100;
        q_luma[i] = static_cast<std::uint8_t>(std::clamp(yv, 1, 255));
        q_chroma[i] = static_cast<std::uint8_t>(std::clamp(cv, 1, 255));
    }

    // 预计算 8x8 正交 DCT 基矩阵 C[u][x] = alpha(u) * 0.5 * cos((2x+1)*u*pi/16)
    std::array<double, 64> dct_cos{};
    for (int u = 0; u < 8; ++u) {
        const double alpha = (u == 0) ? (1.0 / std::sqrt(2.0)) : 1.0;
        for (int x = 0; x < 8; ++x) {
            dct_cos[static_cast<std::size_t>(u * 8 + x)] =
                0.5 * alpha * std::cos(((2.0 * static_cast<double>(x) + 1.0) * static_cast<double>(u) * kPi) / 16.0);
        }
    }

    const auto dc_y_huff = build_huff_table(kDcLumaBits, kDcLumaVals);
    const auto ac_y_huff = build_huff_table(kAcLumaBits, kAcLumaVals);
    const auto dc_c_huff = build_huff_table(kDcChromaBits, kDcChromaVals);
    const auto ac_c_huff = build_huff_table(kAcChromaBits, kAcChromaVals);

    std::vector<std::uint8_t> out;
    out.reserve(4096);

    // SOI
    out.push_back(0xFFu);
    out.push_back(0xD8u);

    // APP0 (JFIF 1.01)
    static constexpr std::array<std::uint8_t, 18> kApp0 = {
        0xFFu, 0xE0u, 0x00u, 0x10u, 'J', 'F', 'I', 'F', 0x00u,
        0x01u, 0x01u, 0x00u, 0x00u, 0x01u, 0x00u, 0x01u, 0x00u, 0x00u,
    };
    out.insert(out.end(), kApp0.begin(), kApp0.end());

    // DQT (Luma ID=0, Chroma ID=1，按 Zig-Zag 顺序写入)
    auto emit_dqt = [&](std::uint8_t id, const std::array<std::uint8_t, 64>& qtab) {
        out.push_back(0xFFu);
        out.push_back(0xDBu);
        write_be16(out, 67u);
        out.push_back(id);
        for (std::size_t k = 0; k < 64; ++k) {
            out.push_back(qtab[kJpegZigZag[k]]);
        }
    };
    emit_dqt(0x00u, q_luma);
    emit_dqt(0x01u, q_chroma);

    // SOF0 (Baseline 4:4:4 YCbCr)
    out.push_back(0xFFu);
    out.push_back(0xC0u);
    write_be16(out, 17u);
    out.push_back(8u);
    write_be16(out, static_cast<std::uint16_t>(bgr.height()));
    write_be16(out, static_cast<std::uint16_t>(bgr.width()));
    out.push_back(3u);
    out.push_back(1u);
    out.push_back(0x11u);
    out.push_back(0u);
    out.push_back(2u);
    out.push_back(0x11u);
    out.push_back(1u);
    out.push_back(3u);
    out.push_back(0x11u);
    out.push_back(1u);

    // DHT
    write_dht(out, 0x00u, kDcLumaBits, kDcLumaVals);
    write_dht(out, 0x10u, kAcLumaBits, kAcLumaVals);
    write_dht(out, 0x01u, kDcChromaBits, kDcChromaVals);
    write_dht(out, 0x11u, kAcChromaBits, kAcChromaVals);

    // SOS
    out.push_back(0xFFu);
    out.push_back(0xDAu);
    write_be16(out, 12u);
    out.push_back(3u);
    out.push_back(1u);
    out.push_back(0x00u);
    out.push_back(2u);
    out.push_back(0x11u);
    out.push_back(3u);
    out.push_back(0x11u);
    out.push_back(0u);
    out.push_back(63u);
    out.push_back(0u);

    JpegBitWriter bw(out);
    int prev_y = 0;
    int prev_cb = 0;
    int prev_cr = 0;
    std::array<double, 64> blk_y{};
    std::array<double, 64> blk_cb{};
    std::array<double, 64> blk_cr{};

    const int w = bgr.width();
    const int h = bgr.height();
    for (int my = 0; my < h; my += 8) {
        for (int mx = 0; mx < w; mx += 8) {
            for (int dy = 0; dy < 8; ++dy) {
                const int sy = std::min(my + dy, h - 1);
                for (int dx = 0; dx < 8; ++dx) {
                    const int sx = std::min(mx + dx, w - 1);
                    const auto* p = bgr.ptr(sx, sy);
                    const double b = static_cast<double>(p[0]);
                    const double g = static_cast<double>(p[1]);
                    const double r = static_cast<double>(p[2]);
                    const std::size_t idx = static_cast<std::size_t>(dy * 8 + dx);
                    blk_y[idx] = (0.299 * r + 0.587 * g + 0.114 * b) - 128.0;
                    blk_cb[idx] = -0.168736 * r - 0.331264 * g + 0.5 * b;
                    blk_cr[idx] = 0.5 * r - 0.418688 * g - 0.081312 * b;
                }
            }
            encode_8x8_block(blk_y, dct_cos, q_luma, dc_y_huff, ac_y_huff, prev_y, bw);
            encode_8x8_block(blk_cb, dct_cos, q_chroma, dc_c_huff, ac_c_huff, prev_cb, bw);
            encode_8x8_block(blk_cr, dct_cos, q_chroma, dc_c_huff, ac_c_huff, prev_cr, bw);
        }
    }
    bw.flush();

    // EOI
    out.push_back(0xFFu);
    out.push_back(0xD9u);
    return out;
}

std::string base64_encode_bytes(const std::uint8_t* data, std::size_t len) {
    if (data == nullptr || len == 0) return {};
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);
    std::size_t i = 0;
    while (i + 3u <= len) {
        const std::uint32_t triple = (static_cast<std::uint32_t>(data[i]) << 16u) |
                                     (static_cast<std::uint32_t>(data[i + 1u]) << 8u) |
                                     static_cast<std::uint32_t>(data[i + 2u]);
        out.push_back(kAlphabet[(triple >> 18u) & 0x3Fu]);
        out.push_back(kAlphabet[(triple >> 12u) & 0x3Fu]);
        out.push_back(kAlphabet[(triple >> 6u) & 0x3Fu]);
        out.push_back(kAlphabet[triple & 0x3Fu]);
        i += 3u;
    }
    const std::size_t rem = len - i;
    if (rem == 1u) {
        const std::uint32_t v = static_cast<std::uint32_t>(data[i]) << 16u;
        out.push_back(kAlphabet[(v >> 18u) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12u) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        const std::uint32_t v = (static_cast<std::uint32_t>(data[i]) << 16u) |
                                (static_cast<std::uint32_t>(data[i + 1u]) << 8u);
        out.push_back(kAlphabet[(v >> 18u) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 12u) & 0x3Fu]);
        out.push_back(kAlphabet[(v >> 6u) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

std::optional<AlbumReviewCrop> build_album_review_crop(const ImageView& frame_bgr,
                                                       const Rect& text_box,
                                                       const CoordMapper& mapper,
                                                       std::string_view tab,
                                                       std::string_view raw_text,
                                                       std::string_view suggested_name,
                                                       bool guessed,
                                                       bool low_confidence,
                                                       bool has_max_badge) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || text_box.empty() || raw_text.empty()) {
        return std::nullopt;
    }
    if (contains_plain_nine_digit_uid(raw_text)) {
        return std::nullopt;
    }

    const double s = mapper.scale();
    const Rect grid_roi = album_grid_ocr_roi(mapper).clamped(frame_bgr.width(), frame_bgr.height());
    if (grid_roi.empty()) {
        return std::nullopt;
    }

    // 严禁保存整屏截图与触碰右下角 UID 区：单格裁剪框严格限定在网格内部且宽高受单格比例约束
    const int cx = text_box.x + text_box.w / 2;
    const int min_half_w = std::max(40, static_cast<int>(std::lround(52.0 * s)));
    const int max_half_w = std::max(min_half_w, static_cast<int>(std::lround(96.0 * s)));
    const int half_w = std::clamp(std::max(text_box.w / 2 + static_cast<int>(std::lround(22.0 * s)),
                                           static_cast<int>(std::lround(74.0 * s))),
                                  min_half_w, max_half_w);

    const int raw_x0 = cx - half_w;
    const int raw_x1 = cx + half_w;
    const int raw_y0 = text_box.y - static_cast<int>(std::lround(138.0 * s));
    const int raw_y1 = text_box.bottom() + static_cast<int>(std::lround(10.0 * s));

    const int x0 = std::clamp(raw_x0, grid_roi.x, grid_roi.right() - 1);
    const int x1 = std::clamp(raw_x1, x0 + 1, grid_roi.right());
    const int y0 = std::clamp(raw_y0, grid_roi.y, grid_roi.bottom() - 1);
    const int y1 = std::clamp(raw_y1, y0 + 1, grid_roi.bottom());

    int cw = x1 - x0;
    int ch = y1 - y0;
    if (cw < 16 || ch < 16) {
        return std::nullopt;
    }
    // 兜底防异常大框：单格裁剪绝不超过整帧 1/3 宽或 1/2 高
    cw = std::min(cw, std::max(16, frame_bgr.width() / 3));
    ch = std::min(ch, std::max(16, frame_bgr.height() / 2));

    const Rect crop_rect = Rect{x0, y0, cw, ch}.clamped(frame_bgr.width(), frame_bgr.height());
    if (crop_rect.w < 16 || crop_rect.h < 16) {
        return std::nullopt;
    }

    Image cell = Image::from_view(frame_bgr.subview(crop_rect));
    if (cell.channels() != 3) {
        cell = to_bgr24(cell.view());
    }
    if (cell.empty()) {
        return std::nullopt;
    }

    if (cell.width() > kAlbumCropMaxDim || cell.height() > kAlbumCropMaxDim) {
        const double ratio = std::min(
            static_cast<double>(kAlbumCropMaxDim) / static_cast<double>(cell.width()),
            static_cast<double>(kAlbumCropMaxDim) / static_cast<double>(cell.height()));
        const int dst_w = std::clamp(static_cast<int>(std::lround(cell.width() * ratio)), 16, kAlbumCropMaxDim);
        const int dst_h = std::clamp(static_cast<int>(std::lround(cell.height() * ratio)), 16, kAlbumCropMaxDim);
        cell = resize(cell.view(), dst_w, dst_h, InterpMode::Area);
    }

    std::vector<std::uint8_t> jpeg = encode_bgr_to_baseline_jpeg(cell.view(), /*quality=*/68);
    if (!validate_album_jpeg_bytes(jpeg)) {
        jpeg = encode_bgr_to_baseline_jpeg(cell.view(), /*quality=*/48);
    }
    if (!validate_album_jpeg_bytes(jpeg)) {
        return std::nullopt;
    }

    AlbumReviewCrop out{};
    out.tab = std::string(tab);
    out.raw_text = std::string(raw_text);
    out.suggested_name = std::string(suggested_name);
    out.guessed = guessed;
    out.low_confidence = low_confidence;
    out.has_max_badge = has_max_badge;
    out.width = cell.width();
    out.height = cell.height();
    out.jpeg_base64 = base64_encode_bytes(jpeg.data(), jpeg.size());
    return out;
}

AlbumSyncResult run_album_sync(TaskContext& ctx,
                               const AlbumSyncConfig& cfg,
                               const HarvestCatalog* injected_catalog) {
    AlbumSyncResult res{};
    if (ctx.frames == nullptr || ctx.ocr == nullptr || ctx.mapper == nullptr ||
        ctx.touch == nullptr || ctx.clock == nullptr) {
        res.message = "图鉴同步上下文不完整";
        return res;
    }

    const AlbumSyncProfile ap = load_album_sync_profile(ctx.resolver);
    HarvestCatalog local_catalog;
    const HarvestCatalog* catalog = injected_catalog;
    if (catalog == nullptr && ctx.resolver != nullptr) {
        if (local_catalog.load_default(*ctx.resolver).ok() && !local_catalog.empty()) {
            catalog = &local_catalog;
        }
    }

    int current_speed = std::clamp(cfg.speed, 0, 3);
    std::unordered_set<std::string> seen_names;
    std::unordered_set<std::string> seen_radiant_names;
    bool skipping_resume = !cfg.resume_category.empty();
    std::string active_major;
    std::vector<std::string> scanned_creature_cats;
    AccountUidTracker uid_tracker{};
    NetworkReconnectGuard net_guard{};

    for (const std::string& cat : cfg.categories) {
        if (ctx.should_stop()) {
            res.stopped = true;
            break;
        }
        if (skipping_resume) {
            if (cat == cfg.resume_category) {
                skipping_resume = false;
            } else {
                continue;
            }
        }

        const std::string target_major = major_for_category(cat);
        if (active_major != target_major) {
            if (cfg.verify_entry) {
                if (!ensure_major_album_page(ctx, ap, target_major)) {
                    if (res.categories_scanned == 0) {
                        res.ok = false;
                        res.message = "未能进入万象收藏-" + std::string(major_header_keyword(target_major)) +
                                      "图鉴页，请确认已处于主世界或万象收藏界面";
                        return res;
                    }
                    detail::emit_warn(ctx, "图鉴同步：未能切入大类「" + target_major + "」，跳过");
                    continue;
                }
            }
            active_major = target_major;
        }

        if (is_extended_major_category(cat)) {
            ++res.categories_scanned;
            res.scanned_categories.push_back(cat);
            if (!scan_extended_major_category(ctx, ap, cfg, net_guard, cat, uid_tracker, current_speed, res)) {
                return res;
            }
            continue;
        }

        SubHeaderInfo tab_header{};
        Image tab_start_frame;
        if (!select_creature_sub_category(ctx, cat, res, &tab_header, &tab_start_frame)) {
            tab_header = SubHeaderInfo{};
            detail::emit_warn(ctx, "图鉴同步：生物子分类「" + cat + "」标题复核未命中，继续尝试扫描");
        }
        // 对齐上游 #752：非覆盖模式下若顶栏进度 owned/total 唯一且精确匹配本地缓存，跳过重扫该分类。
        if (!cfg.overwrite) {
            if (const auto it = cfg.local_counts.find(cat); it != cfg.local_counts.end()) {
                if (auto hdr_cap = ctx.frames->capture(); hdr_cap.ok() && !hdr_cap.value.empty()) {
                    const Rect header_roi = detail::map_720(*ctx.mapper, 70, 15, 760, 75);
                    const auto hdr_hits = ctx.ocr->recognize(hdr_cap.value.view(), header_roi);
                    std::string header_joined;
                    for (const auto& hh : hdr_hits) {
                        if (!header_joined.empty()) header_joined.push_back(' ');
                        header_joined += hh.text;
                    }
                    if (album_header_matches_local_count(header_joined, it->second)) {
                        PETIT_DBG_LOG(ctx, "[ALBUM] skip_cached cat=" + cat + " owned=" +
                                               std::to_string(it->second.owned));
                        uid_tracker.observe_pair(ctx, hdr_cap.value.view(), tab_start_frame.view());
                        res.skipped_categories.push_back(cat);
                        res.skipped_counts[cat] = it->second.owned;
                        emit_album_skipped(ctx, cat, it->second.owned);
                        continue;
                    }
                }
            }
        }
        ++res.categories_scanned;
        res.scanned_categories.push_back(cat);
        scanned_creature_cats.push_back(cat);

        AlbumTabTelemetry tab_tel{};
        tab_tel.category = cat;
        tab_tel.count = tab_header.collected;
        tab_tel.total = tab_header.total;
        std::unordered_set<std::string> tab_seen_names;
        std::unordered_set<std::string> tab_seen_radiant;
        std::unordered_set<std::string> tab_seen_crop_keys;

        scroll_category_to_top(ctx, ap);

        Image prev_frame;
        int stable_streak = 0;
        struct StationarySlotObs {
            Point center{};
            std::vector<AlbumCellObservation> views;
        };
        std::vector<StationarySlotObs> stationary_slots;
        std::vector<AlbumCellObservation> stationary_unboxed;
        int stationary_first_page = -1;
        bool stationary_recorded = false;
        const int slot_match_tol_px = std::max(10, static_cast<int>(std::lround(18.0 * ctx.mapper->scale())));

        // 仅在翻页或当前分类收尾时统一提交静止页内无冲突格位，绝不因后页冲突全局抹除前页已合法确认物种。
        auto commit_agreed = [&](const AlbumCellAgreedResult& agreed, std::vector<std::string>& out_names) {
            if (agreed.conflict || agreed.name.empty()) return;
            if (tab_seen_names.insert(agreed.name).second) {
                tab_tel.names.push_back(agreed.name);
            }
            if (seen_names.insert(agreed.name).second) {
                out_names.push_back(agreed.name);
                res.collected_names.push_back(agreed.name);
            }
            // 对齐上游 PR #1917 + #1939：仅在同帧精确匹配且检测到棕色笔刷金字 MAX、
            // 且同格多视图无名称冲突时自动补记焕彩。
            if (agreed.radiant_max) {
                if (tab_seen_radiant.insert(agreed.name).second) {
                    tab_tel.radiant_names.push_back(agreed.name);
                }
                if (seen_radiant_names.insert(agreed.name).second) {
                    res.radiant_species.push_back(agreed.name);
                }
            }
        };

        auto flush_stationary_slots = [&]() {
            if (!stationary_recorded && stationary_slots.empty() && stationary_unboxed.empty()) {
                stationary_first_page = -1;
                return;
            }
            std::vector<std::string> flushed_names;
            for (const auto& sl : stationary_slots) {
                commit_agreed(reconcile_album_cell_observations(sl.views), flushed_names);
            }
            for (const auto& obs : stationary_unboxed) {
                commit_agreed(reconcile_album_cell_observations({obs}), flushed_names);
            }
            if (stationary_first_page >= 0) {
                emit_album_progress(ctx, cat, stationary_first_page, flushed_names);
            }
            stationary_slots.clear();
            stationary_unboxed.clear();
            stationary_first_page = -1;
            stationary_recorded = false;
        };

        for (int page = 0; page < cfg.max_pages_per_category; ++page) {
            PETIT_OP_ROUND(ctx);
            PETIT_OP_SPAN(common::OpCategory::Action, "album_scan_page");
            if (ctx.should_stop()) {
                res.stopped = true;
                break;
            }

            auto cap = ctx.frames->capture();
            if (!cap.ok() || cap.value.empty()) {
                res.message = "截屏失败";
                return res;
            }
            const ImageView fv = cap.value.view();
            if (const int net_rc = routine::check_network_result(
                    ctx, net_guard, fv, res, nullptr, /*throttled=*/true, /*require_visual_hint=*/true);
                net_rc < 0) {
                return res;
            } else if (net_rc > 0) {
                --page;
                continue;
            }
            const bool same_page_as_prev =
                !prev_frame.empty() && album_grid_frame_delta(prev_frame.view(), fv) < kStableDeltaThreshold;
            if (!same_page_as_prev) {
                flush_stationary_slots();
            }
            const Rect grid_roi = album_grid_ocr_roi(*ctx.mapper);
            const auto hits = ctx.ocr->recognize(fv, grid_roi);

            if (has_reward_popup_text(hits)) {
                const Point dismiss_pt = album_reward_dismiss_point(*ctx.mapper);
                (void)ctx.touch->click(dismiss_pt.x, dismiss_pt.y);
                ++res.popups_dismissed;
                PETIT_DBG_LOG(ctx, "[ALBUM] dismiss_reward_popup total=" +
                                       std::to_string(res.popups_dismissed));
                ctx.clock->sleep_s(0.35);
                continue;
            }

            const bool should_record = !(cat == cfg.resume_category && page < cfg.resume_page);
            if (should_record) {
                if (!stationary_recorded) {
                    stationary_recorded = true;
                    stationary_first_page = page;
                }
                auto maybe_record_crop = [&](const OcrHit& hit,
                                             std::string_view raw_label,
                                             std::string_view suggested,
                                             bool guessed_flag,
                                             bool low_conf_flag,
                                             bool has_max) {
                    if (tab_tel.unmatched_crops.size() >= kAlbumMaxCropsPerTab) return;
                    if (hit.box.empty() || raw_label.empty()) return;
                    const std::string norm_check = fold_trad_to_simp_cjk(
                        HarvestCatalog::normalize_lookup_text(raw_label));
                    if (norm_check.empty() || is_album_ui_stopword(norm_check) ||
                        is_numeric_or_ratio_only(raw_label)) {
                        return;
                    }
                    const std::string dedup_key = std::string(raw_label) + (has_max ? "#1" : "#0");
                    if (!tab_seen_crop_keys.insert(dedup_key).second) return;
                    if (auto crop = build_album_review_crop(
                            fv, hit.box, *ctx.mapper, cat, raw_label, suggested,
                            guessed_flag, low_conf_flag, has_max);
                        crop.has_value()) {
                        tab_tel.unmatched_crops.push_back(*crop);
                        res.unmatched_crops.push_back(std::move(*crop));
                    }
                };

                for (const auto& h : hits) {
                    if (h.text.empty() || h.score < kLowConfidenceCropMinScore) continue;
                    const std::string normalized = normalize_album_ocr_name(h.text, cat);
                    const bool has_max = cfg.check_radiant && !h.box.empty() &&
                                         is_album_creature_radiant_max(fv, h.box, *ctx.mapper);
                    const bool low_conf = (h.score < ap.min_name_ocr_score);

                    if (low_conf) {
                        std::string suggested;
                        if (catalog != nullptr && !catalog->empty()) {
                            suggested = resolve_album_species_with_guess(*catalog, h.text, normalized, cat).canonical_name;
                        }
                        if (!normalized.empty()) {
                            maybe_record_crop(h, h.text, suggested, /*guessed_flag=*/false,
                                              /*low_conf_flag=*/true, has_max);
                        }
                        continue;
                    }

                    std::string resolved;
                    bool was_guessed = false;
                    if (catalog != nullptr && !catalog->empty()) {
                        const auto matched = resolve_album_species_with_guess(*catalog, h.text, normalized, cat);
                        if (!matched.canonical_name.empty()) {
                            if (matched.guessed) {
                                tab_tel.guessed = true;
                                was_guessed = true;
                            }
                            resolved = matched.canonical_name;
                        } else if (!normalized.empty()) {
                            res.unmatched_names.push_back(normalized);
                            maybe_record_crop(h, h.text, {}, /*guessed_flag=*/false,
                                              /*low_conf_flag=*/(h.score < kLowConfidenceCropMaxScore), has_max);
                        }
                    } else {
                        resolved = normalized;
                    }
                    if (!resolved.empty()) {
                        if (was_guessed) {
                            maybe_record_crop(h, h.text, resolved, /*guessed_flag=*/true,
                                              /*low_conf_flag=*/(h.score < kLowConfidenceCropMaxScore), has_max);
                        }
                        // PR #1939：同格多视图严格一致协议 + 同帧 (名称, MAX) 成对采信，
                        // 暂存于当前静止页缓冲，待翻页或结束时统一提交无冲突格位。
                        AlbumCellObservation cell_obs{resolved, was_guessed, /*low_confidence=*/false, has_max};
                        if (!h.box.empty()) {
                            const Point hc = h.box.center();
                            StationarySlotObs* matched_slot = nullptr;
                            for (auto& sl : stationary_slots) {
                                if (std::abs(sl.center.x - hc.x) <= slot_match_tol_px &&
                                    std::abs(sl.center.y - hc.y) <= slot_match_tol_px) {
                                    matched_slot = &sl;
                                    break;
                                }
                            }
                            if (matched_slot == nullptr) {
                                stationary_slots.push_back(StationarySlotObs{hc, {cell_obs}});
                            } else {
                                matched_slot->views.push_back(cell_obs);
                            }
                        } else {
                            stationary_unboxed.push_back(cell_obs);
                        }
                    }
                }
                ++res.pages_scanned;
            }

            if (!prev_frame.empty()) {
                if (same_page_as_prev) {
                    ++stable_streak;
                    if (stable_streak >= cfg.boundary_repeats) {
                        break;
                    }
                } else {
                    stable_streak = 0;
                }
            }
            prev_frame = std::move(cap.value);

            if (page + 1 >= cfg.max_pages_per_category) {
                break;
            }
            const auto& prof = kSpeedProfiles[static_cast<std::size_t>(std::clamp(current_speed, 0, 3))];
            const auto [p_from, p_to] = album_swipe_down_points(*ctx.mapper, prof.swipe_dist_720);
            (void)ctx.touch->swipe(p_from.x, p_from.y, p_to.x, p_to.y, prof.swipe_ms);
            (void)wait_until_grid_settled(ctx, ap, prof.settle_s, current_speed);
        }
        flush_stationary_slots();

        if (!prev_frame.empty()) {
            uid_tracker.observe_pair(ctx, prev_frame.view(), tab_start_frame.view());
        }
        res.tab_telemetry[cat] = std::move(tab_tel);
    }

    res.account_certain = uid_tracker.certain();
    if (!res.stopped) {
        if (!scanned_creature_cats.empty() || !res.collected_names.empty() || !res.skipped_categories.empty()) {
            emit_album_done_with_telemetry(ctx, res.collected_names, res.radiant_species,
                                           scanned_creature_cats, res.skipped_categories,
                                           res.unmatched_names, res.unmatched_crops,
                                           cfg.overwrite, res.account_certain,
                                           uid_tracker.account_hash(), res.tab_telemetry);
        }
        // 与万象收藏领奖任务保持一致：扫描完成后依次退出大类子页 -> 万象收藏主桌 -> 手机菜单 -> 大世界 HUD。
        if (cfg.verify_entry && !ctx.should_stop()) {
            if (auto exit_cap = ctx.frames->capture(); exit_cap.ok() && !exit_cap.value.empty()) {
                if (is_any_major_album_page(ctx, exit_cap.value.view())) {
                    (void)return_to_album_hub(ctx, ap);
                }
            }
            if (!ctx.should_stop()) {
                auto is_in_album_or_subpage = [&ctx](const ImageView& fv) {
                    return is_album_hub_header(ctx, fv) || is_any_major_album_page(ctx, fv);
                };
                (void)detail::close_subapp_and_phone_to_world(
                    ctx, is_in_album_or_subpage, /*close_phone_if_open=*/true);
            }
        }
        res.ok = true;
        res.message = "图鉴同步完成（分类 " + std::to_string(res.categories_scanned) +
                      "，翻页 " + std::to_string(res.pages_scanned) +
                      "，生物匹配 " + std::to_string(res.collected_names.size()) + " 种）";
    } else {
        res.ok = false;
        res.message = "图鉴同步已手动停止（已保存断点进度，累计 " +
                      std::to_string(res.collected_names.size()) + " 种）";
    }
    return res;
}

}  // namespace petit
