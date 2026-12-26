#include "petit/perception/onnx/backpack_item_recognizer.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>
#include <utility>

#include "petit/common/io/binary_le.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"
#include "petit/zh_text.hpp"

namespace petit {
namespace {

constexpr std::size_t kBpbkHeaderBytes = 20u; // 4B magic + 4x uint32 LE
constexpr std::uint32_t kMaxBankClasses = 200000u;
constexpr std::size_t kMaxBankFileBytes = 64u * 1024u * 1024u;
constexpr std::size_t kMaxCatalogFileBytes = 32u * 1024u * 1024u;
constexpr float kMinValidEmbedNorm = 1e-3f;
constexpr float kMinBankRowNorm = 1e-6f;
constexpr int kMaxAliasHops = 4;

bool checked_mul_size(std::size_t a, std::size_t b, std::size_t& out) noexcept {
    if (a == 0u || b == 0u) {
        out = 0u;
        return true;
    }
    if (a > std::numeric_limits<std::size_t>::max() / b) {
        return false;
    }
    out = a * b;
    return true;
}

Result<std::vector<std::uint8_t>> read_binary_file_bounded(const std::filesystem::path& path,
                                                           std::size_t max_bytes) {
    if (path.empty()) {
        return Result<std::vector<std::uint8_t>>::failure(ErrorCode::ModelFileMissing, "empty file path");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return Result<std::vector<std::uint8_t>>::failure(ErrorCode::ModelFileMissing, "file missing or not regular");
    }
    const std::uintmax_t raw_size = std::filesystem::file_size(path, ec);
    if (ec || raw_size == 0u) {
        return Result<std::vector<std::uint8_t>>::failure(ErrorCode::ModelFileMissing, "file is empty");
    }
    if (raw_size > static_cast<std::uintmax_t>(max_bytes)) {
        return Result<std::vector<std::uint8_t>>::failure(ErrorCode::ModelLoadFailed, "file exceeds maximum size limit");
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::vector<std::uint8_t>>::failure(ErrorCode::ModelLoadFailed, "failed to open file");
    }
    std::vector<std::uint8_t> data(static_cast<std::size_t>(raw_size));
    ifs.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!ifs || static_cast<std::size_t>(ifs.gcount()) != data.size()) {
        return Result<std::vector<std::uint8_t>>::failure(ErrorCode::ModelLoadFailed, "short read while loading file");
    }
    return Result<std::vector<std::uint8_t>>::success(std::move(data));
}

float stable_sigmoid(float x) noexcept {
    if (x >= 0.0f) {
        const float z = std::exp(-x);
        return 1.0f / (1.0f + z);
    }
    const float z = std::exp(x);
    return z / (1.0f + z);
}

std::string normalize_tab_key(std::string_view tab) {
    return common::to_lower_ascii(common::trim_ascii_view(tab));
}

std::string normalize_token_key(std::string_view token) {
    return common::to_lower_ascii(common::trim_ascii_view(token));
}

void push_unique_string(std::vector<std::string>& vec, const std::string& val) {
    if (val.empty()) {
        return;
    }
    if (std::find(vec.begin(), vec.end(), val) == vec.end()) {
        vec.push_back(val);
    }
}

struct BackpackInferScratch {
    Image resized_bgr;
    std::vector<float> input_nchw;
    std::vector<float> emb_buf;
    std::vector<float> quality_buf;
    std::vector<float> state_buf;
    std::vector<int64_t> emb_shape;
    std::vector<int64_t> quality_shape;
    std::vector<int64_t> state_shape;
};

BackpackInferScratch& tls_backpack_scratch() {
    thread_local BackpackInferScratch sc;
    return sc;
}

} // namespace

const char* backpack_rarity_to_string(BackpackItemRarity rarity) noexcept {
    switch (rarity) {
    case BackpackItemRarity::Normal: return "Normal";
    case BackpackItemRarity::Blue: return "Blue";
    case BackpackItemRarity::Purple: return "Purple";
    case BackpackItemRarity::Gold: return "Gold";
    case BackpackItemRarity::Radiant: return "Radiant";
    case BackpackItemRarity::Unknown:
    default: return "Unknown";
    }
}

const char* backpack_confidence_to_string(BackpackMatchConfidence confidence) noexcept {
    switch (confidence) {
    case BackpackMatchConfidence::Empty: return "Empty";
    case BackpackMatchConfidence::High: return "High";
    case BackpackMatchConfidence::Uncertain:
    default: return "Uncertain";
    }
}

// ============================================================================
// BackpackPrototypeBank（BPBK v1 解析、目录索引与零分配 SIMD 友好余弦检索）
// ============================================================================

float BackpackPrototypeBank::fp16_to_fp32(std::uint16_t bits) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(bits & 0x8000u) << 16u;
    const std::uint32_t exp = static_cast<std::uint32_t>((bits >> 10u) & 0x1Fu);
    const std::uint32_t mant = static_cast<std::uint32_t>(bits & 0x03FFu);

    std::uint32_t out_bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            out_bits = sign; // +0.0f / -0.0f
        } else {
            // 次正规数规格化：value = mant * 2^-24
            std::uint32_t m = mant;
            std::uint32_t e = 113u; // 127 - 14
            while ((m & 0x0400u) == 0u) {
                m <<= 1u;
                --e;
            }
            m &= 0x03FFu;
            out_bits = sign | (e << 23u) | (m << 13u);
        }
    } else if (exp == 31u) {
        // Inf / NaN（保留载荷位，确保非零尾数继续为 NaN）
        out_bits = sign | (0xFFu << 23u) | (mant << 13u);
    } else {
        out_bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }

    float f = 0.0f;
    std::memcpy(&f, &out_bits, sizeof(float));
    return f;
}

std::uint16_t BackpackPrototypeBank::fp32_to_fp16(float value) noexcept {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(std::uint32_t));
    const std::uint16_t sign = static_cast<std::uint16_t>((bits >> 16u) & 0x8000u);
    const int exp = static_cast<int>((bits >> 23u) & 0xFFu) - 127;
    const std::uint32_t mant = bits & 0x007FFFFFu;

    if (exp == 128) {
        if (mant == 0u) {
            return static_cast<std::uint16_t>(sign | 0x7C00u); // Inf
        }
        const std::uint16_t nan_payload = static_cast<std::uint16_t>((mant >> 13u) | 1u);
        return static_cast<std::uint16_t>(sign | 0x7C00u | (nan_payload & 0x03FFu));
    }
    if (exp > 15) {
        return static_cast<std::uint16_t>(sign | 0x7C00u); // 溢出饱和为 Inf
    }
    if (exp < -24) {
        return sign; // 下溢归零
    }
    if (exp < -14) {
        // 次正规数就近舍入到偶
        const std::uint32_t full_mant = mant | 0x00800000u;
        const int shift = -14 - exp + 13;
        const std::uint32_t half_lsb = std::uint32_t{1u} << (shift - 1);
        const std::uint32_t rounded = (full_mant + half_lsb + ((full_mant >> shift) & 1u) - 1u) >> shift;
        return static_cast<std::uint16_t>(sign | (rounded & 0x03FFu));
    }

    // 正规数就近舍入到偶
    const std::uint32_t biased_exp = static_cast<std::uint32_t>(exp + 15);
    const std::uint32_t round_bit = 0x00001000u;
    std::uint32_t rounded_mant = mant + round_bit + ((mant >> 13u) & 1u) - 1u;
    std::uint32_t final_exp = biased_exp;
    if ((rounded_mant & 0x00800000u) != 0u) {
        rounded_mant = 0u;
        ++final_exp;
        if (final_exp >= 31u) {
            return static_cast<std::uint16_t>(sign | 0x7C00u);
        }
    }
    return static_cast<std::uint16_t>(sign | (final_exp << 10u) | ((rounded_mant >> 13u) & 0x03FFu));
}

std::string BackpackPrototypeBank::normalize_item_name(std::string_view name) {
    const std::string_view trimmed = common::trim_ascii_view(name);
    if (trimmed.empty()) {
        return {};
    }
    const std::string zh_norm = normalize_zh_recipe_name(trimmed);
    return common::to_lower_ascii(common::trim_ascii_view(zh_norm));
}

void BackpackPrototypeBank::reset() noexcept {
    num_classes_ = 0;
    catalog_loaded_ = false;
    prototypes_.clear();
    entries_.clear();
    entry_tab_ids_.clear();
    entry_is_card_.clear();
    tab_name_to_id_.clear();
    aliases_exact_.clear();
    aliases_norm_.clear();
    token_to_names_.clear();
    name_to_tokens_.clear();
}

std::uint16_t BackpackPrototypeBank::find_tab_id(std::string_view tab) const noexcept {
    const std::string key = normalize_tab_key(tab);
    if (key.empty()) {
        return 0u;
    }
    const auto it = tab_name_to_id_.find(key);
    return (it != tab_name_to_id_.end()) ? it->second : 0u;
}

Result<void> BackpackPrototypeBank::load_bank_bytes(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kBpbkHeaderBytes) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed, "BPBK bank truncated (<20 bytes header)");
    }
    if (bytes[0] != 'B' || bytes[1] != 'P' || bytes[2] != 'B' || bytes[3] != 'K') {
        return Result<void>::failure(ErrorCode::ModelLoadFailed, "BPBK magic mismatch");
    }

    const std::uint32_t version = common::read_le32(bytes.data() + 4u);
    const std::uint32_t num_classes = common::read_le32(bytes.data() + 8u);
    const std::uint32_t embed_dim = common::read_le32(bytes.data() + 12u);
    const std::uint32_t meta_len = common::read_le32(bytes.data() + 16u);

    if (version != kFormatVersion) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     "BPBK unsupported version=" + std::to_string(version));
    }
    if (num_classes == 0u || num_classes > kMaxBankClasses) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     "BPBK invalid num_classes=" + std::to_string(num_classes));
    }
    if (embed_dim != static_cast<std::uint32_t>(kEmbedDim)) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     "BPBK unsupported embed_dim=" + std::to_string(embed_dim));
    }
    if (static_cast<std::size_t>(meta_len) > bytes.size() - kBpbkHeaderBytes) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed, "BPBK metadata length exceeds file size");
    }

    std::size_t payload_elems = 0u;
    std::size_t payload_bytes = 0u;
    if (!checked_mul_size(static_cast<std::size_t>(num_classes), static_cast<std::size_t>(embed_dim), payload_elems) ||
        !checked_mul_size(payload_elems, sizeof(std::uint16_t), payload_bytes)) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed, "BPBK payload size overflow");
    }
    const std::size_t payload_offset = kBpbkHeaderBytes + static_cast<std::size_t>(meta_len);
    if (bytes.size() - payload_offset != payload_bytes) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     "BPBK exact payload size mismatch (expected " +
                                         std::to_string(payload_bytes) + ", got " +
                                         std::to_string(bytes.size() - payload_offset) + ")");
    }

    std::vector<BackpackCatalogEntry> next_entries(static_cast<std::size_t>(num_classes));
    for (std::uint32_t i = 0u; i < num_classes; ++i) {
        next_entries[i].class_index = static_cast<int>(i);
    }

    if (meta_len > 0u) {
        const std::string_view meta_sv(
            reinterpret_cast<const char*>(bytes.data() + kBpbkHeaderBytes),
            static_cast<std::size_t>(meta_len));
        const auto parsed = parse_json(meta_sv);
        if (!parsed.ok() || !parsed.value.is_object()) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "BPBK metadata JSON invalid");
        }
        if (const auto* tids = parsed.value.find("template_ids"); tids != nullptr) {
            if (!tids->is_array() || tids->as_array().size() != static_cast<std::size_t>(num_classes)) {
                return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                             "BPBK metadata template_ids count mismatch");
            }
            const auto& arr = tids->as_array();
            for (std::size_t i = 0; i < arr.size(); ++i) {
                if (arr[i].is_string()) {
                    next_entries[i].template_id = arr[i].as_string();
                }
            }
        }
        if (const auto* iids = parsed.value.find("item_ids"); iids != nullptr) {
            if (!iids->is_array() || iids->as_array().size() != static_cast<std::size_t>(num_classes)) {
                return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                             "BPBK metadata item_ids count mismatch");
            }
            const auto& arr = iids->as_array();
            for (std::size_t i = 0; i < arr.size(); ++i) {
                if (arr[i].is_number()) {
                    next_entries[i].item_id = arr[i].as_int(0);
                }
            }
        }
    }

    // 加载期将全部 FP16 原型解包为连续 L2 归一化 FP32 矩阵，同时严格拦截 NaN/Inf/退化零向量。
    std::vector<float> next_protos(payload_elems, 0.0f);
    const std::uint8_t* raw_fp16 = bytes.data() + payload_offset;
    for (std::size_t row = 0; row < static_cast<std::size_t>(num_classes); ++row) {
        float* dst = next_protos.data() + row * static_cast<std::size_t>(kEmbedDim);
        const std::uint8_t* src = raw_fp16 + row * static_cast<std::size_t>(kEmbedDim) * sizeof(std::uint16_t);
        double norm_sq = 0.0;
        for (int d = 0; d < kEmbedDim; ++d) {
            const std::uint16_t h = common::read_le16(src + static_cast<std::size_t>(d) * 2u);
            const float v = fp16_to_fp32(h);
            if (!std::isfinite(v)) {
                return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                             "BPBK prototype row " + std::to_string(row) + " contains NaN/Inf");
            }
            dst[d] = v;
            norm_sq += static_cast<double>(v) * static_cast<double>(v);
        }
        const double norm = std::sqrt(norm_sq);
        if (!std::isfinite(norm) || norm < static_cast<double>(kMinBankRowNorm)) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                         "BPBK prototype row " + std::to_string(row) + " has degenerate norm");
        }
        const float inv_norm = static_cast<float>(1.0 / norm);
        for (int d = 0; d < kEmbedDim; ++d) {
            dst[d] *= inv_norm;
        }
    }

    reset();
    num_classes_ = static_cast<int>(num_classes);
    prototypes_ = std::move(next_protos);
    entries_ = std::move(next_entries);
    entry_tab_ids_.assign(entries_.size(), 0u);
    entry_is_card_.assign(entries_.size(), 0u);
    return Result<void>::success();
}

Result<void> BackpackPrototypeBank::load_bank_file(const std::filesystem::path& bank_path) {
    auto bytes_res = read_binary_file_bounded(bank_path, kMaxBankFileBytes);
    if (!bytes_res.ok()) {
        return Result<void>::failure(bytes_res.code, std::move(bytes_res.error));
    }
    return load_bank_bytes(bytes_res.value);
}

Result<void> BackpackPrototypeBank::load_catalog_json(std::string_view json_text) {
    if (!loaded()) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed, "load bank before loading catalog");
    }
    const auto parsed = parse_json(json_text);
    if (!parsed.ok()) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     "catalog JSON parse failed: " + parsed.error);
    }

    const JsonValue* items_val = nullptr;
    const JsonValue* aliases_val = nullptr;
    const JsonValue* tokens_val = nullptr;

    if (parsed.value.is_object()) {
        if (const auto* ver = parsed.value.find("version"); ver != nullptr) {
            if (!ver->is_number() || ver->as_int(0) != 1) {
                return Result<void>::failure(ErrorCode::ModelLoadFailed, "catalog unsupported version");
            }
        }
        items_val = parsed.value.find("items");
        aliases_val = parsed.value.find("aliases");
        tokens_val = parsed.value.find("ingredient_tokens");
    } else if (parsed.value.is_array()) {
        // 兼容轻量数组目录（如 flower_dock_catalog.json 的 [{"idx":0,"n":"黄百合","bud":0}, ...]）。
        items_val = &parsed.value;
    } else {
        return Result<void>::failure(ErrorCode::ModelLoadFailed, "catalog root must be object or array");
    }

    if (items_val == nullptr || !items_val->is_array()) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed, "catalog missing items array");
    }
    const auto& items = items_val->as_array();
    if (items.size() != static_cast<std::size_t>(num_classes_)) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     "catalog items size (" + std::to_string(items.size()) +
                                         ") != bank num_classes (" + std::to_string(num_classes_) + ")");
    }

    // 先在临时容器中校验和构建，全部成功后再原子提交，避免半加载污染既有状态。
    std::vector<BackpackCatalogEntry> next_entries = entries_;
    std::vector<std::uint16_t> next_tab_ids(items.size(), 0u);
    std::vector<std::uint8_t> next_is_card(items.size(), 0u);
    std::unordered_map<std::string, std::uint16_t> next_tab_map;

    auto intern_local_tab = [&](std::string_view tab) -> std::uint16_t {
        const std::string key = normalize_tab_key(tab);
        if (key.empty()) {
            return 0u;
        }
        if (const auto it = next_tab_map.find(key); it != next_tab_map.end()) {
            return it->second;
        }
        if (next_tab_map.size() >= std::numeric_limits<std::uint16_t>::max() - 1u) {
            return 0u;
        }
        const auto id = static_cast<std::uint16_t>(next_tab_map.size() + 1u);
        next_tab_map.emplace(key, id);
        return id;
    };

    for (std::size_t i = 0; i < items.size(); ++i) {
        if (!items[i].is_object()) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                         "catalog item[" + std::to_string(i) + "] is not an object");
        }
        auto& dst = next_entries[i];
        dst.class_index = static_cast<int>(i);

        if (const auto* v = items[i].find("id"); v != nullptr && v->is_number()) {
            dst.item_id = v->as_int(dst.item_id);
        } else if (const auto* pv = items[i].find("primary_item_id"); pv != nullptr && pv->is_number()) {
            dst.item_id = pv->as_int(dst.item_id);
        } else if (const auto* idx_v = items[i].find("idx"); idx_v != nullptr && idx_v->is_number()) {
            dst.item_id = idx_v->as_int(dst.item_id);
        }

        if (const auto* v = items[i].find("n"); v != nullptr && v->is_string()) {
            dst.canonical_name = v->as_string();
        } else if (const auto* cv = items[i].find("canonical_name"); cv != nullptr && cv->is_string()) {
            dst.canonical_name = cv->as_string();
        }

        if (const auto* v = items[i].find("t"); v != nullptr && v->is_string()) {
            dst.bpp_tab = v->as_string();
        } else if (const auto* tv = items[i].find("bpp_tab"); tv != nullptr && tv->is_string()) {
            dst.bpp_tab = tv->as_string();
        }

        if (const auto* v = items[i].find("c"); v != nullptr) {
            dst.is_card = v->is_bool() ? v->as_bool(false) : (v->as_int(0) != 0);
        } else if (const auto* cv = items[i].find("is_card"); cv != nullptr) {
            dst.is_card = cv->is_bool() ? cv->as_bool(false) : (cv->as_int(0) != 0);
        }

        next_tab_ids[i] = intern_local_tab(dst.bpp_tab);
        next_is_card[i] = dst.is_card ? 1u : 0u;
    }

    std::unordered_map<std::string, std::string> next_aliases_exact;
    std::unordered_map<std::string, std::string> next_aliases_norm;
    if (aliases_val != nullptr) {
        if (!aliases_val->is_object()) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "catalog aliases must be object");
        }
        for (const auto& [k, v] : aliases_val->as_object()) {
            if (!v.is_string()) {
                continue;
            }
            const std::string_view k_trim = common::trim_ascii_view(k);
            const std::string_view v_trim = common::trim_ascii_view(v.as_string());
            if (k_trim.empty() || v_trim.empty()) {
                continue;
            }
            std::string val_str(v_trim);
            next_aliases_exact[std::string(k_trim)] = val_str;
            const std::string k_norm = normalize_item_name(k_trim);
            if (!k_norm.empty()) {
                next_aliases_norm[k_norm] = val_str;
            }
        }
    }

    auto resolve_alias_local = [&](std::string_view raw) -> std::string {
        std::string cur(common::trim_ascii_view(raw));
        for (int hop = 0; hop < kMaxAliasHops && !cur.empty(); ++hop) {
            if (const auto it = next_aliases_exact.find(cur); it != next_aliases_exact.end()) {
                if (it->second == cur) break;
                cur = it->second;
                continue;
            }
            const std::string norm = normalize_item_name(cur);
            if (const auto it = next_aliases_norm.find(norm); it != next_aliases_norm.end()) {
                if (it->second == cur) break;
                cur = it->second;
                continue;
            }
            break;
        }
        return cur;
    };

    std::unordered_map<std::string, std::vector<std::string>> next_token_to_names;
    std::unordered_map<std::string, std::vector<std::string>> next_name_to_tokens;
    if (tokens_val != nullptr) {
        if (!tokens_val->is_object()) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "catalog ingredient_tokens must be object");
        }
        for (const auto& [raw_tok, arr_val] : tokens_val->as_object()) {
            const std::string tok_key = normalize_token_key(raw_tok);
            if (tok_key.empty() || !arr_val.is_array()) {
                continue;
            }
            auto& names_vec = next_token_to_names[tok_key];
            for (const auto& item_v : arr_val.as_array()) {
                if (!item_v.is_string()) {
                    continue;
                }
                const std::string trimmed_name(common::trim_ascii_view(item_v.as_string()));
                if (trimmed_name.empty()) {
                    continue;
                }
                push_unique_string(names_vec, trimmed_name);
                const std::string norm_raw = normalize_item_name(trimmed_name);
                if (!norm_raw.empty()) {
                    push_unique_string(next_name_to_tokens[norm_raw], tok_key);
                }
                const std::string resolved = resolve_alias_local(trimmed_name);
                const std::string norm_res = normalize_item_name(resolved);
                if (!norm_res.empty() && norm_res != norm_raw) {
                    push_unique_string(next_name_to_tokens[norm_res], tok_key);
                }
            }
        }
    }

    entries_ = std::move(next_entries);
    entry_tab_ids_ = std::move(next_tab_ids);
    entry_is_card_ = std::move(next_is_card);
    tab_name_to_id_ = std::move(next_tab_map);
    aliases_exact_ = std::move(next_aliases_exact);
    aliases_norm_ = std::move(next_aliases_norm);
    token_to_names_ = std::move(next_token_to_names);
    name_to_tokens_ = std::move(next_name_to_tokens);
    catalog_loaded_ = true;
    return Result<void>::success();
}

Result<void> BackpackPrototypeBank::load_catalog_file(const std::filesystem::path& catalog_path) {
    auto bytes_res = read_binary_file_bounded(catalog_path, kMaxCatalogFileBytes);
    if (!bytes_res.ok()) {
        return Result<void>::failure(bytes_res.code, std::move(bytes_res.error));
    }
    const std::string_view sv(
        reinterpret_cast<const char*>(bytes_res.value.data()),
        bytes_res.value.size());
    return load_catalog_json(sv);
}

Result<void> BackpackPrototypeBank::load(const std::filesystem::path& bank_path,
                                         const std::filesystem::path& catalog_path) {
    BackpackPrototypeBank next;
    auto bank_res = next.load_bank_file(bank_path);
    if (!bank_res.ok()) {
        return bank_res;
    }
    if (!catalog_path.empty()) {
        auto cat_res = next.load_catalog_file(catalog_path);
        if (!cat_res.ok()) {
            return cat_res;
        }
    }
    *this = std::move(next);
    return Result<void>::success();
}

const BackpackCatalogEntry* BackpackPrototypeBank::entry(int class_index) const noexcept {
    if (class_index < 0 || static_cast<std::size_t>(class_index) >= entries_.size()) {
        return nullptr;
    }
    return &entries_[static_cast<std::size_t>(class_index)];
}

const float* BackpackPrototypeBank::prototype_row(int class_index) const noexcept {
    if (!loaded() || class_index < 0 || class_index >= num_classes_) {
        return nullptr;
    }
    return prototypes_.data() + static_cast<std::size_t>(class_index) * static_cast<std::size_t>(kEmbedDim);
}

BackpackBankMatch BackpackPrototypeBank::match(const float* emb128, const BackpackScanOptions& opts) const {
    BackpackBankMatch out{};
    if (!loaded() || emb128 == nullptr) {
        return out;
    }
    for (int d = 0; d < kEmbedDim; ++d) {
        if (!std::isfinite(emb128[d])) {
            return out;
        }
    }

    // 在进入 4,043 类主循环前将 tab 过滤条件折叠为纯栈上 uint16 集合，保证内循环零字符串比较与零堆分配。
    bool filter_tabs = false;
    std::array<std::uint16_t, 16> allowed_tabs{};
    std::size_t allowed_tab_count = 0u;
    std::vector<std::uint16_t> overflow_tabs;

    auto add_allowed_tab = [&](std::string_view tab_sv) {
        const std::uint16_t tid = find_tab_id(tab_sv);
        if (tid == 0u) {
            return;
        }
        if (allowed_tab_count < allowed_tabs.size()) {
            allowed_tabs[allowed_tab_count++] = tid;
        } else {
            overflow_tabs.push_back(tid);
        }
    };

    if (!opts.tabs.empty()) {
        filter_tabs = true;
        for (const auto& t : opts.tabs) {
            add_allowed_tab(t);
        }
    } else if (!opts.tab.empty()) {
        filter_tabs = true;
        add_allowed_tab(opts.tab);
    }

    if (filter_tabs && allowed_tab_count == 0u && overflow_tabs.empty()) {
        return out;
    }

    auto tab_matches = [&](std::uint16_t tid) noexcept -> bool {
        if (!filter_tabs) return true;
        if (tid == 0u) return false;
        for (std::size_t i = 0; i < allowed_tab_count; ++i) {
            if (allowed_tabs[i] == tid) return true;
        }
        for (std::uint16_t extra : overflow_tabs) {
            if (extra == tid) return true;
        }
        return false;
    };

    int top1_idx = -1;
    int top2_idx = -1;
    float top1_cos = -2.0f;
    float top2_cos = -2.0f;

    const float* protos = prototypes_.data();
    const std::uint16_t* tab_ids = entry_tab_ids_.data();
    const std::uint8_t* is_cards = entry_is_card_.data();

    for (int i = 0; i < num_classes_; ++i) {
        if (opts.exclude_cards && is_cards[i] != 0u) {
            continue;
        }
        if (filter_tabs && !tab_matches(tab_ids[i])) {
            continue;
        }
        const float* row = protos + static_cast<std::size_t>(i) * static_cast<std::size_t>(kEmbedDim);
        float s0 = 0.0f;
        float s1 = 0.0f;
        float s2 = 0.0f;
        float s3 = 0.0f;
        for (int d = 0; d < kEmbedDim; d += 4) {
            s0 += emb128[d + 0] * row[d + 0];
            s1 += emb128[d + 1] * row[d + 1];
            s2 += emb128[d + 2] * row[d + 2];
            s3 += emb128[d + 3] * row[d + 3];
        }
        const float dot = (s0 + s1) + (s2 + s3);
        if (dot > top1_cos) {
            top2_cos = top1_cos;
            top2_idx = top1_idx;
            top1_cos = dot;
            top1_idx = i;
        } else if (dot > top2_cos) {
            top2_cos = dot;
            top2_idx = i;
        }
    }

    if (top1_idx < 0) {
        return out;
    }

    out.top1_index = top1_idx;
    out.top2_index = top2_idx;
    out.top1_cos = top1_cos;
    out.top2_cos = (top2_idx >= 0) ? top2_cos : 0.0f;
    out.margin = (top2_idx >= 0) ? (top1_cos - top2_cos) : std::max(0.0f, top1_cos);
    out.confidence = (out.top1_cos >= opts.min_top1_cos && out.margin >= opts.min_margin)
                         ? BackpackMatchConfidence::High
                         : BackpackMatchConfidence::Uncertain;

    const auto& e = entries_[static_cast<std::size_t>(top1_idx)];
    out.item_id = e.item_id;
    out.template_id = e.template_id;
    out.canonical_name = e.canonical_name;
    out.bpp_tab = e.bpp_tab;
    out.is_card = e.is_card;
    return out;
}

std::string BackpackPrototypeBank::resolve_alias(std::string_view name) const {
    std::string cur(common::trim_ascii_view(name));
    if (cur.empty()) {
        return cur;
    }
    for (int hop = 0; hop < kMaxAliasHops; ++hop) {
        if (const auto it = aliases_exact_.find(cur); it != aliases_exact_.end()) {
            if (it->second == cur) break;
            cur = it->second;
            continue;
        }
        const std::string norm = normalize_item_name(cur);
        if (!norm.empty()) {
            if (const auto it = aliases_norm_.find(norm); it != aliases_norm_.end()) {
                if (it->second == cur) break;
                cur = it->second;
                continue;
            }
        }
        break;
    }
    return cur;
}

bool BackpackPrototypeBank::names_match(std::string_view predicted, std::string_view query) const {
    const std::string pred_norm = normalize_item_name(resolve_alias(predicted));
    const std::string query_norm = normalize_item_name(resolve_alias(query));
    return !pred_norm.empty() && pred_norm == query_norm;
}

std::vector<std::string> BackpackPrototypeBank::resolve_ingredient_tokens(std::string_view canonical_name) const {
    std::vector<std::string> out;
    const std::string norm_raw = normalize_item_name(canonical_name);
    if (!norm_raw.empty()) {
        if (const auto it = name_to_tokens_.find(norm_raw); it != name_to_tokens_.end()) {
            for (const auto& tok : it->second) {
                push_unique_string(out, tok);
            }
        }
    }
    const std::string resolved = resolve_alias(canonical_name);
    const std::string norm_res = normalize_item_name(resolved);
    if (!norm_res.empty() && norm_res != norm_raw) {
        if (const auto it = name_to_tokens_.find(norm_res); it != name_to_tokens_.end()) {
            for (const auto& tok : it->second) {
                push_unique_string(out, tok);
            }
        }
    }
    return out;
}

std::vector<std::string> BackpackPrototypeBank::names_for_ingredient_token(std::string_view token) const {
    const std::string key = normalize_token_key(token);
    if (key.empty()) {
        return {};
    }
    if (const auto it = token_to_names_.find(key); it != token_to_names_.end()) {
        return it->second;
    }
    return {};
}

// ============================================================================
// BackpackItemRecognizer（96x96 三头双轨推理、空格预检与 3 连败会话熔断）
// ============================================================================

BackpackItemRecognizer::BackpackItemRecognizer(BackpackItemRecognizer&& other) noexcept
    : ncnn_session_(std::move(other.ncnn_session_)),
      ort_session_(std::move(other.ort_session_)),
      bank_(std::move(other.bank_)),
      input_tensor_name_(std::move(other.input_tensor_name_)),
      output_tensor_names_(std::move(other.output_tensor_names_)),
      telemetry_observer_(other.telemetry_observer_),
      test_infer_hook_(std::move(other.test_infer_hook_)),
      consecutive_failures_(other.consecutive_failures_.exchange(0, std::memory_order_acq_rel)),
      circuit_open_(other.circuit_open_.exchange(false, std::memory_order_acq_rel)),
      circuit_logged_(other.circuit_logged_.exchange(false, std::memory_order_acq_rel)),
      empty_count_(other.empty_count_.exchange(0u, std::memory_order_relaxed)),
      high_count_(other.high_count_.exchange(0u, std::memory_order_relaxed)),
      uncertain_count_(other.uncertain_count_.exchange(0u, std::memory_order_relaxed)),
      failure_count_(other.failure_count_.exchange(0u, std::memory_order_relaxed)),
      circuit_open_trips_(other.circuit_open_trips_.exchange(0u, std::memory_order_relaxed)),
      margin_micro_sum_(other.margin_micro_sum_.exchange(0u, std::memory_order_relaxed)),
      margin_samples_(other.margin_samples_.exchange(0u, std::memory_order_relaxed)) {
    other.telemetry_observer_ = nullptr;
}

BackpackItemRecognizer& BackpackItemRecognizer::operator=(BackpackItemRecognizer&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    ncnn_session_ = std::move(other.ncnn_session_);
    ort_session_ = std::move(other.ort_session_);
    bank_ = std::move(other.bank_);
    input_tensor_name_ = std::move(other.input_tensor_name_);
    output_tensor_names_ = std::move(other.output_tensor_names_);
    telemetry_observer_ = other.telemetry_observer_;
    other.telemetry_observer_ = nullptr;
    test_infer_hook_ = std::move(other.test_infer_hook_);
    consecutive_failures_.store(other.consecutive_failures_.exchange(0, std::memory_order_acq_rel),
                                std::memory_order_release);
    circuit_open_.store(other.circuit_open_.exchange(false, std::memory_order_acq_rel),
                        std::memory_order_release);
    circuit_logged_.store(other.circuit_logged_.exchange(false, std::memory_order_acq_rel),
                          std::memory_order_release);
    empty_count_.store(other.empty_count_.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
    high_count_.store(other.high_count_.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
    uncertain_count_.store(other.uncertain_count_.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
    failure_count_.store(other.failure_count_.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
    circuit_open_trips_.store(other.circuit_open_trips_.exchange(0u, std::memory_order_relaxed),
                              std::memory_order_relaxed);
    margin_micro_sum_.store(other.margin_micro_sum_.exchange(0u, std::memory_order_relaxed),
                            std::memory_order_relaxed);
    margin_samples_.store(other.margin_samples_.exchange(0u, std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
}

BackpackRecognizerStats BackpackItemRecognizer::stats() const noexcept {
    BackpackRecognizerStats out{};
    out.empty_count = empty_count_.load(std::memory_order_relaxed);
    out.high_count = high_count_.load(std::memory_order_relaxed);
    out.uncertain_count = uncertain_count_.load(std::memory_order_relaxed);
    out.failure_count = failure_count_.load(std::memory_order_relaxed);
    out.circuit_open_trips = circuit_open_trips_.load(std::memory_order_relaxed);
    out.margin_sum = static_cast<double>(margin_micro_sum_.load(std::memory_order_relaxed)) / 1e6;
    out.margin_samples = margin_samples_.load(std::memory_order_relaxed);
    out.circuit_open = circuit_open_.load(std::memory_order_acquire);
    return out;
}

void BackpackItemRecognizer::reset_circuit_breaker() noexcept {
    consecutive_failures_.store(0, std::memory_order_release);
    circuit_open_.store(false, std::memory_order_release);
    circuit_logged_.store(false, std::memory_order_release);
}

void BackpackItemRecognizer::reset() noexcept {
    ncnn_session_.reset();
    ort_session_.reset();
    bank_.reset();
    test_infer_hook_ = {};
    input_tensor_name_ = "input";
    output_tensor_names_ = {"emb", "quality", "state"};
    reset_circuit_breaker();
    empty_count_.store(0u, std::memory_order_relaxed);
    high_count_.store(0u, std::memory_order_relaxed);
    uncertain_count_.store(0u, std::memory_order_relaxed);
    failure_count_.store(0u, std::memory_order_relaxed);
    circuit_open_trips_.store(0u, std::memory_order_relaxed);
    margin_micro_sum_.store(0u, std::memory_order_relaxed);
    margin_samples_.store(0u, std::memory_order_relaxed);
}

void BackpackItemRecognizer::set_infer_hook_for_test(TestInferHook hook) {
    test_infer_hook_ = std::move(hook);
    reset_circuit_breaker();
}

bool BackpackItemRecognizer::load_ncnn(const std::filesystem::path& param_path,
                                       const std::filesystem::path& bin_path,
                                       int intra_threads,
                                       std::string* err_out) {
    ort_session_.reset();
    test_infer_hook_ = {};
    input_tensor_name_ = "in0";
    output_tensor_names_ = {"out0", "out1", "out2"};
    if (!ncnn_session_.load(param_path, bin_path, intra_threads, err_out, kInputW, kInputH, 3)) {
        return false;
    }
    if (ncnn_session_.output_count() < 3u) {
        ncnn_session_.reset();
        if (err_out != nullptr) {
            *err_out = "backpack_item ncnn model expects 3 output blobs (out0/out1/out2)";
        }
        return false;
    }
    if (const std::string in0 = ncnn_session_.input_name(0); !in0.empty()) {
        input_tensor_name_ = in0;
    }
    for (std::size_t i = 0; i < 3u; ++i) {
        if (const std::string out_i = ncnn_session_.output_name(i); !out_i.empty()) {
            output_tensor_names_[i] = out_i;
        }
    }
    reset_circuit_breaker();
    return true;
}

bool BackpackItemRecognizer::load_onnx(const std::filesystem::path& model_path,
                                       int intra_threads,
                                       std::string* err_out,
                                       InferenceEp ep) {
    ncnn_session_.reset();
    test_infer_hook_ = {};
    input_tensor_name_ = "input";
    output_tensor_names_ = {"emb", "quality", "state"};
    if (!ort_session_.load(model_path, intra_threads, err_out, ep)) {
        return false;
    }
    if (const std::string in0 = ort_session_.input_name(0); !in0.empty()) {
        input_tensor_name_ = in0;
    }
    const std::size_t out_cnt = ort_session_.output_count();
    if (out_cnt < 3u) {
        ort_session_.reset();
        if (err_out != nullptr) {
            *err_out = "backpack_item onnx model expects 3 outputs (emb/quality/state)";
        }
        return false;
    }
    // 优先绑定规范名 emb/quality/state；若导出重命名则按顺序回退第 0/1/2 个真实输出名。
    std::vector<std::string> actual_names;
    actual_names.reserve(out_cnt);
    for (std::size_t i = 0; i < out_cnt; ++i) {
        actual_names.push_back(ort_session_.output_name(i));
    }
    constexpr std::array<const char*, 3> kCanonical = {"emb", "quality", "state"};
    for (std::size_t i = 0; i < 3u; ++i) {
        if (std::find(actual_names.begin(), actual_names.end(), kCanonical[i]) != actual_names.end()) {
            output_tensor_names_[i] = kCanonical[i];
        } else if (!actual_names[i].empty()) {
            output_tensor_names_[i] = actual_names[i];
        }
    }
    reset_circuit_breaker();
    return true;
}

bool BackpackItemRecognizer::load_bank(const std::filesystem::path& bank_path,
                                       const std::filesystem::path& catalog_path,
                                       std::string* err_out) {
    auto res = bank_.load(bank_path, catalog_path);
    if (!res.ok()) {
        if (err_out != nullptr) {
            *err_out = res.error;
        }
        return false;
    }
    if (err_out != nullptr) {
        err_out->clear();
    }
    return true;
}

void BackpackItemRecognizer::set_bank(BackpackPrototypeBank bank) {
    bank_ = std::move(bank);
}

void BackpackItemRecognizer::record_inference_failure(std::string_view reason) const noexcept {
    failure_count_.fetch_add(1u, std::memory_order_relaxed);
    const int streak = consecutive_failures_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (streak >= kCircuitBreakerThreshold) {
        if (!circuit_open_.exchange(true, std::memory_order_acq_rel)) {
            circuit_open_trips_.fetch_add(1u, std::memory_order_relaxed);
        }
        if (!circuit_logged_.exchange(true, std::memory_order_acq_rel)) {
            const std::string msg =
                "backpack_item 连续 " + std::to_string(streak) +
                " 次推理异常，已触发会话熔断回退传统识别: " + std::string(reason);
            perception::onnx::ModelDiagnostics::instance().emit_log(common::LogLevel::Warn, msg);
            perception::onnx::ModelDiagnostics::instance().report_model_error(
                "backpack_item", ErrorCode::ModelInferFailed, msg);
        }
    }
}

void BackpackItemRecognizer::record_inference_success() const noexcept {
    consecutive_failures_.store(0, std::memory_order_release);
}

Rect BackpackItemRecognizer::make_square_icon_crop(const Rect& cell_rect,
                                                   double center_y_bias,
                                                   double scale) noexcept {
    if (cell_rect.empty()) {
        return {};
    }
    const double clamped_bias = std::clamp(center_y_bias, 0.0, 1.0);
    const double clamped_scale = std::clamp(scale, 0.1, 1.0);
    const int base_side = std::min(cell_rect.w, cell_rect.h);
    const int side = std::clamp(static_cast<int>(std::lround(static_cast<double>(base_side) * clamped_scale)),
                                1,
                                base_side);
    const double cx = static_cast<double>(cell_rect.x) + static_cast<double>(cell_rect.w) * 0.5;
    const double cy = static_cast<double>(cell_rect.y) + static_cast<double>(cell_rect.h) * clamped_bias;
    const int max_x = cell_rect.x + cell_rect.w - side;
    const int max_y = cell_rect.y + cell_rect.h - side;
    const int rx = std::clamp(static_cast<int>(std::lround(cx - static_cast<double>(side) * 0.5)),
                              cell_rect.x,
                              max_x);
    const int ry = std::clamp(static_cast<int>(std::lround(cy - static_cast<double>(side) * 0.5)),
                              cell_rect.y,
                              max_y);
    return Rect{rx, ry, side, side};
}

bool BackpackItemRecognizer::is_slot_likely_empty(const ImageView& bgr_frame,
                                                  const Rect& crop_roi,
                                                  float luma_range_thr,
                                                  float chroma_std_thr) noexcept {
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return true;
    }
    const Rect r = crop_roi.clamped(bgr_frame.width(), bgr_frame.height());
    if (r.w < 4 || r.h < 4) {
        return true;
    }

    // 仅采中心 60% 区域，避开格位边框、选中高亮外圈与角标数字干扰。
    const int pad_x = r.w / 5;
    const int pad_y = r.h / 5;
    const int x0 = r.x + pad_x;
    const int y0 = r.y + pad_y;
    const int x1 = std::max(x0 + 1, r.right() - pad_x);
    const int y1 = std::max(y0 + 1, r.bottom() - pad_y);
    const int step = (std::min(x1 - x0, y1 - y0) >= 16) ? 2 : 1;
    const int c = bgr_frame.channels();

    std::array<std::uint16_t, 256> luma_hist{};
    double sum_cb = 0.0;
    double sum_cr = 0.0;
    double sum_cb2 = 0.0;
    double sum_cr2 = 0.0;
    int count = 0;

    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* row = bgr_frame.row(y);
        for (int x = x0; x < x1; x += step) {
            const std::uint8_t* px = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(c);
            const int b = px[0];
            const int g = px[1];
            const int rv = px[2];
            const int luma = (29 * b + 150 * g + 77 * rv) >> 8;
            ++luma_hist[static_cast<std::size_t>(std::clamp(luma, 0, 255))];
            const double cb = static_cast<double>(b - luma);
            const double cr = static_cast<double>(rv - luma);
            sum_cb += cb;
            sum_cr += cr;
            sum_cb2 += cb * cb;
            sum_cr2 += cr * cr;
            ++count;
        }
    }

    if (count <= 0) {
        return true;
    }

    // 5%-95% 灰度极差：抗 1~2 颗噪点像素，同时任何真实物品前景都会产生明显亮度跨度或色度方差。
    const int lo_target = std::max(1, (count * 5 + 99) / 100);
    const int hi_target = std::max(lo_target, (count * 95 + 99) / 100);
    int acc = 0;
    int p05 = 0;
    int p95 = 255;
    bool got_lo = false;
    for (int v = 0; v < 256; ++v) {
        acc += luma_hist[static_cast<std::size_t>(v)];
        if (!got_lo && acc >= lo_target) {
            p05 = v;
            got_lo = true;
        }
        if (acc >= hi_target) {
            p95 = v;
            break;
        }
    }
    const float luma_range = static_cast<float>(std::max(0, p95 - p05));

    const double inv_n = 1.0 / static_cast<double>(count);
    const double mean_cb = sum_cb * inv_n;
    const double mean_cr = sum_cr * inv_n;
    const double var_cb = std::max(0.0, sum_cb2 * inv_n - mean_cb * mean_cb);
    const double var_cr = std::max(0.0, sum_cr2 * inv_n - mean_cr * mean_cr);
    const float chroma_std = static_cast<float>(std::sqrt(var_cb + var_cr));

    return luma_range < luma_range_thr && chroma_std < chroma_std_thr;
}

bool BackpackItemRecognizer::parse_outputs(std::span<const float> emb_raw,
                                           std::span<const float> quality_logits,
                                           std::span<const float> state_logits,
                                           BackpackSlotEmbedding& out) noexcept {
    if (emb_raw.size() < static_cast<std::size_t>(kEmbedDim) ||
        quality_logits.size() < static_cast<std::size_t>(kNumRarities) ||
        state_logits.size() < static_cast<std::size_t>(kNumStates)) {
        return false;
    }

    double norm_sq = 0.0;
    for (int i = 0; i < kEmbedDim; ++i) {
        const float v = emb_raw[static_cast<std::size_t>(i)];
        if (!std::isfinite(v)) {
            return false;
        }
        norm_sq += static_cast<double>(v) * static_cast<double>(v);
    }
    const double norm = std::sqrt(norm_sq);
    if (!std::isfinite(norm) || norm < static_cast<double>(kMinValidEmbedNorm)) {
        return false;
    }

    float max_q = -std::numeric_limits<float>::infinity();
    for (int i = 0; i < kNumRarities; ++i) {
        const float q = quality_logits[static_cast<std::size_t>(i)];
        if (!std::isfinite(q)) {
            return false;
        }
        if (q > max_q) {
            max_q = q;
        }
    }
    for (int i = 0; i < kNumStates; ++i) {
        if (!std::isfinite(state_logits[static_cast<std::size_t>(i)])) {
            return false;
        }
    }

    const float inv_norm = static_cast<float>(1.0 / norm);
    for (int i = 0; i < kEmbedDim; ++i) {
        out.emb[static_cast<std::size_t>(i)] = emb_raw[static_cast<std::size_t>(i)] * inv_norm;
    }

    double exp_sum = 0.0;
    std::array<double, kNumRarities> exps{};
    for (int i = 0; i < kNumRarities; ++i) {
        const double e = std::exp(static_cast<double>(quality_logits[static_cast<std::size_t>(i)] - max_q));
        exps[static_cast<std::size_t>(i)] = e;
        exp_sum += e;
    }
    if (!std::isfinite(exp_sum) || exp_sum <= 1e-12) {
        return false;
    }
    int best_q = 0;
    float best_p = -1.0f;
    for (int i = 0; i < kNumRarities; ++i) {
        const float p = static_cast<float>(exps[static_cast<std::size_t>(i)] / exp_sum);
        out.rarity_probs[static_cast<std::size_t>(i)] = p;
        if (p > best_p) {
            best_p = p;
            best_q = i;
        }
    }
    out.rarity = static_cast<BackpackItemRarity>(best_q);

    out.state.selected_prob = stable_sigmoid(state_logits[0]);
    out.state.cooldown_prob = stable_sigmoid(state_logits[1]);
    out.state.new_badge_prob = stable_sigmoid(state_logits[2]);
    out.state.special_badge_prob = stable_sigmoid(state_logits[3]);
    return true;
}

std::optional<BackpackSlotEmbedding> BackpackItemRecognizer::extract_embedding(const ImageView& bgr_frame,
                                                                               const Rect& crop_roi) const {
    if (circuit_open_.load(std::memory_order_acquire) || !model_ready()) {
        return std::nullopt;
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return std::nullopt;
    }
    const ImageView crop = bgr_frame.subview(crop_roi);
    if (crop.empty()) {
        return std::nullopt;
    }

    BackpackInferScratch& sc = tls_backpack_scratch();
    // 直接缩放至 96x96 并打包 RGB/255 NCHW（ImageNet mean/std 已融合进 conv_stem，严禁重复减均值）。
    if (!perception::onnx::resize_area_and_pack_nchw_into(crop, kInputW, kInputH, sc.resized_bgr, sc.input_nchw)) {
        return std::nullopt;
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    double infer_ms = 0.0;
    sc.emb_buf.clear();
    sc.quality_buf.clear();
    sc.state_buf.clear();

    if (test_infer_hook_) {
        std::string hook_err;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = test_infer_hook_(sc.input_nchw.data(), sc.emb_buf, sc.quality_buf, sc.state_buf, hook_err);
        infer_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!ok) {
            record_inference_failure(hook_err.empty() ? std::string_view("test_infer_hook_failed")
                                                      : std::string_view(hook_err));
            return std::nullopt;
        }
    } else if (ncnn_session_.loaded()) {
        const std::array<NcnnSession::MultiOutputTarget, 3> targets = {{
            {output_tensor_names_[0].c_str(), 0u, &sc.emb_buf, &sc.emb_shape},
            {output_tensor_names_[1].c_str(), 1u, &sc.quality_buf, &sc.quality_shape},
            {output_tensor_names_[2].c_str(), 2u, &sc.state_buf, &sc.state_shape},
        }};
        const auto rr = ncnn_session_.run_float_multi_into_result(
            input_tensor_name_.c_str(), sc.input_nchw.data(), in_shape, targets.data(), targets.size(), &infer_ms);
        if (!rr.ok()) {
            record_inference_failure(rr.error);
            return std::nullopt;
        }
    } else if (ort_session_.loaded()) {
        const std::array<OrtSession::MultiOutputTarget, 3> targets = {{
            {output_tensor_names_[0].c_str(), &sc.emb_buf, &sc.emb_shape},
            {output_tensor_names_[1].c_str(), &sc.quality_buf, &sc.quality_shape},
            {output_tensor_names_[2].c_str(), &sc.state_buf, &sc.state_shape},
        }};
        const auto rr = ort_session_.run_float_multi_into_result(
            input_tensor_name_.c_str(), sc.input_nchw.data(), in_shape, targets.data(), targets.size(), &infer_ms);
        if (!rr.ok()) {
            record_inference_failure(rr.error);
            return std::nullopt;
        }
    } else {
        return std::nullopt;
    }

    BackpackSlotEmbedding out{};
    if (!parse_outputs(sc.emb_buf, sc.quality_buf, sc.state_buf, out)) {
        record_inference_failure("invalid or NaN/degenerate backpack_item output");
        return std::nullopt;
    }

    record_inference_success();
    out.active_ep = active_ep();
    out.infer_ms = infer_ms;
    return out;
}

std::optional<BackpackSlotPrediction> BackpackItemRecognizer::classify_crop(const ImageView& bgr_frame,
                                                                            const Rect& crop_roi,
                                                                            const BackpackScanOptions& opts) const {
    if (circuit_open_.load(std::memory_order_acquire) || !ready()) {
        return std::nullopt;
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return std::nullopt;
    }
    const Rect clamped = crop_roi.clamped(bgr_frame.width(), bgr_frame.height());
    if (clamped.empty()) {
        return std::nullopt;
    }

    if (!opts.skip_empty_check &&
        is_slot_likely_empty(bgr_frame, clamped, opts.empty_luma_range_thr, opts.empty_chroma_std_thr)) {
        empty_count_.fetch_add(1u, std::memory_order_relaxed);
        BackpackSlotPrediction empty_pred{};
        empty_pred.roi = clamped;
        empty_pred.confidence = BackpackMatchConfidence::Empty;
        empty_pred.rarity = BackpackItemRarity::Unknown;
        empty_pred.active_ep = active_ep();
        return empty_pred;
    }

    const auto emb = extract_embedding(bgr_frame, clamped);
    if (!emb.has_value()) {
        return std::nullopt;
    }

    const BackpackBankMatch m = bank_.match(emb->emb.data(), opts);
    if (m.confidence == BackpackMatchConfidence::High) {
        high_count_.fetch_add(1u, std::memory_order_relaxed);
    } else if (m.confidence == BackpackMatchConfidence::Uncertain) {
        uncertain_count_.fetch_add(1u, std::memory_order_relaxed);
    } else {
        empty_count_.fetch_add(1u, std::memory_order_relaxed);
    }
    if (m.top1_index >= 0 && std::isfinite(m.margin)) {
        const double clamped_margin = std::clamp(static_cast<double>(m.margin), 0.0, 2.0);
        const auto micro = static_cast<std::uint64_t>(std::llround(clamped_margin * 1e6));
        margin_micro_sum_.fetch_add(micro, std::memory_order_relaxed);
        margin_samples_.fetch_add(1u, std::memory_order_relaxed);
    }
    BackpackSlotPrediction pred{};
    pred.roi = clamped;
    pred.confidence = m.confidence;
    pred.class_index = m.top1_index;
    pred.top2_class_index = m.top2_index;
    pred.item_id = m.item_id;
    pred.template_id = m.template_id;
    pred.canonical_name = m.canonical_name;
    pred.bpp_tab = m.bpp_tab;
    pred.is_card = m.is_card;
    pred.top1_cos = m.top1_cos;
    pred.top2_cos = m.top2_cos;
    pred.margin = m.margin;
    pred.rarity = emb->rarity;
    pred.rarity_probs = emb->rarity_probs;
    pred.state = emb->state;
    pred.active_ep = emb->active_ep;
    pred.infer_ms = emb->infer_ms;

    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        perception::onnx::ClassificationObservation obs{};
        obs.label = pred.class_index;
        obs.confidence = static_cast<double>(std::clamp(pred.top1_cos, 0.0f, 1.0f));
        obs.elapsed_ms = emb->infer_ms;
        obs.check_oscillation = false;
        if (m.confidence == BackpackMatchConfidence::Uncertain) {
            obs.force_hard = true;
            obs.hard_trigger_override = "backpack_uncertain";
        }
        obs.margin = std::isfinite(m.margin) ? static_cast<double>(m.margin) : -1.0;
        obs.sub_source = "backpack_bank";
        obs.variant = "mobile_exp";
        obs.model_stem = "backpack_item";
        obs.active_ep = emb->active_ep;
        telemetry_observer_->observe_classification(perception::onnx::ModelId::BackpackItem, obs);
    }
    return pred;
}

void BackpackItemRecognizer::observe_external_bank_match(const BackpackSlotEmbedding& emb,
                                                         const BackpackBankMatch& match,
                                                         const char* sub_source) const noexcept {
    if (telemetry_observer_ == nullptr || !telemetry_observer_->is_enabled()) {
        return;
    }
    try {
        perception::onnx::ClassificationObservation obs{};
        obs.label = match.top1_index;
        obs.confidence = static_cast<double>(std::clamp(match.top1_cos, 0.0f, 1.0f));
        obs.elapsed_ms = emb.infer_ms;
        obs.check_oscillation = false;
        if (match.confidence != BackpackMatchConfidence::High) {
            obs.force_hard = true;
            obs.hard_trigger_override = "flower_uncertain";
        }
        obs.margin = std::isfinite(match.margin) ? static_cast<double>(match.margin) : -1.0;
        obs.sub_source = (sub_source != nullptr && sub_source[0] != '\0') ? sub_source : "flower_dock_bank";
        obs.variant = "mobile_exp";
        obs.model_stem = "flower_dock_bank";
        obs.active_ep = emb.active_ep;
        telemetry_observer_->observe_classification(perception::onnx::ModelId::BackpackItem, obs);
    } catch (const std::exception& ex) {
        // 遥测旁路异常限流记账后吞掉，内层再兜底捕获避免 report_model_error 抛异常触发 noexcept terminate。
        try {
            perception::onnx::ModelDiagnostics::instance().report_model_error(
                "flower_dock_bank", ErrorCode::TaskInternalError, ex.what());
        } catch (...) {
        }
    } catch (...) {
        try {
            perception::onnx::ModelDiagnostics::instance().report_model_error(
                "flower_dock_bank", ErrorCode::TaskInternalError, "telemetry_observe_exception");
        } catch (...) {
        }
    }
}

std::optional<std::vector<BackpackSlotPrediction>> BackpackItemRecognizer::scan_slots(
    const ImageView& bgr_frame,
    const std::vector<Rect>& slot_rois,
    const BackpackScanOptions& opts) const {
    if (circuit_open_.load(std::memory_order_acquire) || !ready()) {
        return std::nullopt;
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3) {
        return std::nullopt;
    }

    std::vector<BackpackSlotPrediction> results;
    results.reserve(slot_rois.size());
    for (const Rect& roi : slot_rois) {
        const Rect clamped = roi.clamped(bgr_frame.width(), bgr_frame.height());
        if (clamped.empty()) {
            empty_count_.fetch_add(1u, std::memory_order_relaxed);
            BackpackSlotPrediction empty_pred{};
            empty_pred.roi = clamped;
            empty_pred.confidence = BackpackMatchConfidence::Empty;
            empty_pred.rarity = BackpackItemRarity::Unknown;
            empty_pred.active_ep = active_ep();
            results.push_back(std::move(empty_pred));
            continue;
        }
        auto pred = classify_crop(bgr_frame, clamped, opts);
        if (!pred.has_value()) {
            return std::nullopt;
        }
        results.push_back(std::move(*pred));
    }
    return results;
}

} // namespace petit
