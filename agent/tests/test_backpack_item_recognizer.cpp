#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/json_lite.hpp"
#include "petit/ncnn_session.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/perception/onnx/mobile_exp_models.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"
#include "petit/resource_resolver.hpp"

namespace fs = std::filesystem;

namespace {

using petit::ActiveExecutionProvider;
using petit::BackpackBankMatch;
using petit::BackpackItemRarity;
using petit::BackpackItemRecognizer;
using petit::BackpackMatchConfidence;
using petit::BackpackPrototypeBank;
using petit::BackpackRecognizerStats;
using petit::BackpackScanOptions;
using petit::BackpackSlotEmbedding;
using petit::BackpackSlotPrediction;
using petit::CoastalAiBundle;
using petit::CoastalAiLoadOptions;
using petit::Image;
using petit::InferenceConfig;
using petit::InferenceEp;
using petit::PixelFormat;
using petit::Rect;
using petit::ResourceResolver;
using petit::perception::onnx::ModelId;
using petit::perception::onnx::ModelRegistry;
using petit::perception::onnx::ModelRegistryConfig;

void append_le32(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void append_le16(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

std::vector<std::uint8_t> build_synthetic_bpbk(const std::vector<std::array<float, 128>>& rows,
                                               const std::string& meta_json,
                                               std::uint32_t version = 1u,
                                               std::uint32_t embed_dim = 128u) {
    std::vector<std::uint8_t> out;
    out.push_back('B');
    out.push_back('P');
    out.push_back('B');
    out.push_back('K');
    append_le32(out, version);
    append_le32(out, static_cast<std::uint32_t>(rows.size()));
    append_le32(out, embed_dim);
    append_le32(out, static_cast<std::uint32_t>(meta_json.size()));
    out.insert(out.end(), meta_json.begin(), meta_json.end());
    for (const auto& r : rows) {
        for (float f : r) {
            append_le16(out, BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    return out;
}

std::array<float, 128> make_unit_basis(int axis, float secondary_axis_weight = 0.0f, int secondary_axis = -1) {
    std::array<float, 128> v{};
    v[static_cast<std::size_t>(axis)] = 1.0f;
    if (secondary_axis >= 0 && secondary_axis != axis) {
        v[static_cast<std::size_t>(secondary_axis)] = secondary_axis_weight;
    }
    double norm_sq = 0.0;
    for (float x : v) norm_sq += static_cast<double>(x) * static_cast<double>(x);
    const float inv = static_cast<float>(1.0 / std::sqrt(norm_sq));
    for (float& x : v) x *= inv;
    return v;
}

Image make_textured_slot_frame(int w, int h, bool draw_icon_in_first_slot) {
    Image img(w, h, PixelFormat::BGR24);
    img.fill_bgr(215, 224, 232); // 均匀浅米色背包空格底色
    if (draw_icon_in_first_slot) {
        // 在 (10, 10, 80, 80) 中心绘制高对比彩色物品图案
        for (int y = 26; y < 74; ++y) {
            for (int x = 26; x < 74; ++x) {
                const int dx = x - 50;
                const int dy = y - 50;
                if (dx * dx + dy * dy <= 20 * 20) {
                    img.set_bgr(x, y,
                                static_cast<std::uint8_t>((x * 5) & 0xFF),
                                static_cast<std::uint8_t>(40 + (y * 3) % 180),
                                static_cast<std::uint8_t>(210 - (dx + 20) * 3));
                }
            }
        }
    }
    return img;
}

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& tag) {
        std::error_code ec;
        path_ = fs::temp_directory_path(ec) / ("petit_test_backpack_" + tag);
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }
    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

void write_bytes_file(const fs::path& p, const std::vector<std::uint8_t>& data) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

bool read_varint(const std::vector<std::uint8_t>& buf, std::size_t& pos, std::uint64_t& out) {
    out = 0u;
    int shift = 0;
    while (pos < buf.size() && shift < 64) {
        const std::uint8_t b = buf[pos++];
        out |= static_cast<std::uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) return true;
        shift += 7;
    }
    return false;
}

// 仅用于离线单测兼容宿主机 ORT 1.17.1：复制原始导出 .onnx 到临时目录时剥离未被引用的 ai.onnx.ml 等非默认 opset_import
// （与 scripts/quantize_onnx_models.py::strip_unused_opset_imports 语义一致，不改动原导出文件）。
bool copy_onnx_stripping_unused_opsets(const fs::path& src, const fs::path& dst) {
    std::ifstream ifs(src, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::vector<std::uint8_t> in((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (in.empty()) return false;

    std::vector<std::uint8_t> out;
    out.reserve(in.size());
    std::size_t pos = 0u;
    while (pos < in.size()) {
        const std::size_t field_start = pos;
        std::uint64_t tag = 0u;
        if (!read_varint(in, pos, tag)) return false;
        const std::uint64_t field_num = tag >> 3u;
        const std::uint64_t wire_type = tag & 0x7u;

        std::size_t payload_start = pos;
        std::size_t payload_len = 0u;
        if (wire_type == 0u) {
            std::uint64_t v = 0u;
            if (!read_varint(in, pos, v)) return false;
        } else if (wire_type == 1u) {
            if (pos + 8u > in.size()) return false;
            pos += 8u;
        } else if (wire_type == 2u) {
            std::uint64_t len = 0u;
            if (!read_varint(in, pos, len) || len > in.size() - pos) return false;
            payload_start = pos;
            payload_len = static_cast<std::size_t>(len);
            pos += payload_len;
        } else if (wire_type == 5u) {
            if (pos + 4u > in.size()) return false;
            pos += 4u;
        } else {
            return false;
        }

        // ModelProto.opset_import (field 8, length-delimited OperatorSetIdProto): 仅保留默认域 "" / "ai.onnx"。
        bool drop = false;
        if (field_num == 8u && wire_type == 2u) {
            std::size_t sub = payload_start;
            const std::size_t sub_end = payload_start + payload_len;
            std::string domain;
            while (sub < sub_end) {
                std::uint64_t stag = 0u;
                if (!read_varint(in, sub, stag)) break;
                const std::uint64_t snum = stag >> 3u;
                const std::uint64_t swire = stag & 0x7u;
                if (swire == 0u) {
                    std::uint64_t sv = 0u;
                    if (!read_varint(in, sub, sv)) break;
                } else if (swire == 2u) {
                    std::uint64_t slen = 0u;
                    if (!read_varint(in, sub, slen) || slen > sub_end - sub) break;
                    if (snum == 1u) {
                        domain.assign(reinterpret_cast<const char*>(in.data() + sub), static_cast<std::size_t>(slen));
                    }
                    sub += static_cast<std::size_t>(slen);
                } else if (swire == 1u) {
                    if (sub + 8u > sub_end) break;
                    sub += 8u;
                } else if (swire == 5u) {
                    if (sub + 4u > sub_end) break;
                    sub += 4u;
                } else {
                    break;
                }
            }
            if (!domain.empty() && domain != "ai.onnx") {
                drop = true;
            }
        }
        if (!drop) {
            out.insert(out.end(),
                       in.begin() + static_cast<std::ptrdiff_t>(field_start),
                       in.begin() + static_cast<std::ptrdiff_t>(pos));
        }
    }

    write_bytes_file(dst, out);
    return true;
}

double read_test_clock(void* ctx) noexcept {
    return *static_cast<const double*>(ctx);
}

PETIT_TEST(test_ieee754_fp16_decode_and_encode) {
    // 正负零
    const float pos_zero = BackpackPrototypeBank::fp16_to_fp32(0x0000u);
    const float neg_zero = BackpackPrototypeBank::fp16_to_fp32(0x8000u);
    EXPECT_EQ(pos_zero, 0.0f);
    EXPECT_EQ(neg_zero, 0.0f);
    EXPECT_FALSE(std::signbit(pos_zero));
    EXPECT_TRUE(std::signbit(neg_zero));

    // 标准正负数
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x3C00u), 1.0f, 1e-7);     // +1.0
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0xBC00u), -1.0f, 1e-7);    // -1.0
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x3800u), 0.5f, 1e-7);     // +0.5
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0xC000u), -2.0f, 1e-7);    // -2.0
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x3555u), 0.33325195f, 1e-5);
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x7BFFu), 65504.0f, 1e-3); // 最大正规数

    // 次正规数：最小 2^-24 与最大 1023 * 2^-24
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x0001u), std::ldexp(1.0f, -24), 1e-12);
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x8001u), -std::ldexp(1.0f, -24), 1e-12);
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x03FFu), std::ldexp(1023.0f, -24), 1e-10);
    EXPECT_NEAR(BackpackPrototypeBank::fp16_to_fp32(0x0400u), std::ldexp(1.0f, -14), 1e-10); // 最小正规数

    // Inf & NaN
    EXPECT_TRUE(std::isinf(BackpackPrototypeBank::fp16_to_fp32(0x7C00u)));
    EXPECT_FALSE(std::signbit(BackpackPrototypeBank::fp16_to_fp32(0x7C00u)));
    EXPECT_TRUE(std::isinf(BackpackPrototypeBank::fp16_to_fp32(0xFC00u)));
    EXPECT_TRUE(std::signbit(BackpackPrototypeBank::fp16_to_fp32(0xFC00u)));
    EXPECT_TRUE(std::isnan(BackpackPrototypeBank::fp16_to_fp32(0x7E00u)));

    // 往返编码精度检验（单位向量分量范围 [-1, 1]）
    const float samples[] = {0.0f, 1.0f, -1.0f, 0.25f, -0.75f, 0.088388f, -0.12345f, 1e-5f};
    for (float s : samples) {
        const std::uint16_t h = BackpackPrototypeBank::fp32_to_fp16(s);
        const float back = BackpackPrototypeBank::fp16_to_fp32(h);
        EXPECT_NEAR(back, s, std::max(1e-3f * std::fabs(s), 1e-6f));
    }
}

PETIT_TEST(test_bpbk_validation_catalog_filters_aliases_and_open_set) {
    // 构造 4 类合成原型库：
    // 0: 苹果 (Planting, 非卡)
    // 1: 鲈鱼 (Creatures, 非卡)
    // 2: 菜谱:烤鱼 (RecipeCard, 卡片)
    // 3: 和煦花果茶_可以喝 (Consumables, 非卡)
    std::vector<std::array<float, 128>> rows = {
        make_unit_basis(0),
        make_unit_basis(1),
        make_unit_basis(2),
        make_unit_basis(3),
    };
    // 故意放大第 0 行范数 2.5x，验证加载期会自动重新 L2 归一化。
    for (float& v : rows[0]) v *= 2.5f;

    const std::string meta = R"({"template_ids":["t_apple","t_bass","t_recipe","t_tea"],"item_ids":[101,202,303,404]})";
    const auto valid_bytes = build_synthetic_bpbk(rows, meta);

    // 1. 损坏/截断/越界/畸形输入全部严格拒收
    {
        BackpackPrototypeBank bad;
        EXPECT_FALSE(bad.load_bank_bytes({}).ok());
        std::vector<std::uint8_t> short_hdr(10u, 0u);
        EXPECT_FALSE(bad.load_bank_bytes(short_hdr).ok());

        auto bad_magic = valid_bytes;
        bad_magic[0] = 'X';
        EXPECT_FALSE(bad.load_bank_bytes(bad_magic).ok());

        auto bad_ver = build_synthetic_bpbk(rows, meta, /*version=*/2u);
        EXPECT_FALSE(bad.load_bank_bytes(bad_ver).ok());

        auto bad_dim = build_synthetic_bpbk(rows, meta, /*version=*/1u, /*embed_dim=*/64u);
        EXPECT_FALSE(bad.load_bank_bytes(bad_dim).ok());

        auto truncated = valid_bytes;
        truncated.pop_back();
        EXPECT_FALSE(bad.load_bank_bytes(truncated).ok());

        auto trailing = valid_bytes;
        trailing.push_back(0x00u);
        EXPECT_FALSE(bad.load_bank_bytes(trailing).ok());

        // 零向量行拒收
        auto zero_rows = rows;
        zero_rows[1].fill(0.0f);
        EXPECT_FALSE(bad.load_bank_bytes(build_synthetic_bpbk(zero_rows, meta)).ok());

        // NaN 行拒收
        auto nan_rows = rows;
        nan_rows[2][0] = std::numeric_limits<float>::quiet_NaN();
        EXPECT_FALSE(bad.load_bank_bytes(build_synthetic_bpbk(nan_rows, meta)).ok());

        // metadata 长度与 num_classes 不匹配拒收
        EXPECT_FALSE(bad.load_bank_bytes(build_synthetic_bpbk(rows, R"({"template_ids":["only_one"]})")).ok());
    }

    // 2. 正常加载 + 归一化校验 + 紧凑目录加载与错位拦截
    BackpackPrototypeBank bank;
    EXPECT_TRUE(bank.load_bank_bytes(valid_bytes).ok());
    EXPECT_TRUE(bank.loaded());
    EXPECT_EQ(bank.num_classes(), 4);
    EXPECT_EQ(bank.entry(0)->item_id, 101);
    EXPECT_EQ(bank.entry(0)->template_id, "t_apple");
    EXPECT_NEAR(bank.prototype_row(0)[0], 1.0f, 1e-4);

    // 目录数量与 bank 不匹配必须失败且不污染已加载 bank
    EXPECT_FALSE(bank.load_catalog_json(R"({"version":1,"items":[{"id":101,"n":"苹果","t":"Planting","c":0}]})").ok());
    EXPECT_FALSE(bank.has_catalog());

    const std::string catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 101, "n": "苹果", "t": "Planting", "c": 0},
            {"id": 202, "n": "鲈鱼", "t": "Creatures", "c": false},
            {"id": 303, "n": "菜谱:烤鱼", "t": "RecipeCard", "c": 1},
            {"id": 404, "n": "和煦花果茶_可以喝", "t": "Consumables", "c": 0}
        ],
        "aliases": {
            "和煦花果茶": "和煦花果茶_可以喝",
            "小鲈鱼": "鲈鱼"
        },
        "ingredient_tokens": {
            "apple": ["苹果"],
            "any_fruit": ["苹果"],
            "any_fish": ["鲈鱼"],
            "warm_tea": ["和煦花果茶"]
        }
    })";
    EXPECT_TRUE(bank.load_catalog_json(catalog_json).ok());
    EXPECT_TRUE(bank.has_catalog());
    EXPECT_EQ(bank.entry(2)->is_card, true);
    EXPECT_EQ(bank.entry(3)->canonical_name, "和煦花果茶_可以喝");

    // 别名与繁简/菜谱归一匹配
    EXPECT_EQ(bank.resolve_alias("和煦花果茶"), "和煦花果茶_可以喝");
    EXPECT_EQ(bank.resolve_alias("  小鲈鱼  "), "鲈鱼");
    EXPECT_TRUE(bank.names_match("和煦花果茶_可以喝", "和煦花果茶"));
    EXPECT_TRUE(bank.names_match("苹果", "蘋果")); // 繁简无关
    EXPECT_TRUE(bank.names_match("土豆", "馬鈴薯")); // 繁中菜谱地区别名
    EXPECT_FALSE(bank.names_match("苹果", "鲈鱼"));

    // 食材词元正反查（支持直接名与别名解析后的规范名）
    const auto apple_tokens = bank.resolve_ingredient_tokens("苹果");
    EXPECT_EQ(apple_tokens.size(), 2u);
    EXPECT_TRUE(std::find(apple_tokens.begin(), apple_tokens.end(), "apple") != apple_tokens.end());
    EXPECT_TRUE(std::find(apple_tokens.begin(), apple_tokens.end(), "any_fruit") != apple_tokens.end());

    const auto tea_tokens = bank.resolve_ingredient_tokens("和煦花果茶_可以喝");
    EXPECT_EQ(tea_tokens.size(), 1u);
    EXPECT_EQ(tea_tokens[0], "warm_tea");
    const auto fish_names = bank.names_for_ingredient_token("ANY_FISH");
    EXPECT_EQ(fish_names.size(), 1u);
    EXPECT_EQ(fish_names[0], "鲈鱼");

    // 3. 精确匹配、开放集阈值/margin 门控、tab 过滤与 exclude_cards 过滤
    const auto q_apple = make_unit_basis(0);
    {
        const BackpackBankMatch m = bank.match(q_apple.data());
        EXPECT_EQ(m.confidence, BackpackMatchConfidence::High);
        EXPECT_EQ(m.top1_index, 0);
        EXPECT_EQ(m.canonical_name, "苹果");
        EXPECT_NEAR(m.top1_cos, 1.0f, 1e-4);
        EXPECT_TRUE(m.margin > 0.9f);
    }

    // 模糊混淆查询（top1=0.86, top2=0.51 -> 高置信；但若两类接近 top1=0.75, top2=0.66 -> Uncertain）
    {
        const auto ambiguous = make_unit_basis(0, /*secondary_axis_weight=*/0.92f, /*secondary_axis=*/1);
        BackpackScanOptions opts{};
        opts.min_top1_cos = 0.70f;
        opts.min_margin = 0.10f;
        const BackpackBankMatch m = bank.match(ambiguous.data(), opts);
        EXPECT_EQ(m.top1_index, 0);
        EXPECT_EQ(m.top2_index, 1);
        EXPECT_EQ(m.confidence, BackpackMatchConfidence::Uncertain); // margin < 0.10 被开放集门控拒识
    }

    // 未知新类（正交于全部已知原型 -> top1_cos=0.0 -> Uncertain）
    {
        const auto unseen = make_unit_basis(99);
        const BackpackBankMatch m = bank.match(unseen.data());
        EXPECT_EQ(m.confidence, BackpackMatchConfidence::Uncertain);
        EXPECT_NEAR(m.top1_cos, 0.0f, 1e-5);
    }

    // exclude_cards 过滤卡片类
    {
        const auto q_card = make_unit_basis(2, 0.25f, 1);
        BackpackScanOptions with_cards{};
        with_cards.min_top1_cos = 0.50f;
        EXPECT_EQ(bank.match(q_card.data(), with_cards).top1_index, 2);

        BackpackScanOptions no_cards = with_cards;
        no_cards.exclude_cards = true;
        no_cards.min_top1_cos = 0.15f;
        const BackpackBankMatch filtered = bank.match(q_card.data(), no_cards);
        EXPECT_EQ(filtered.top1_index, 1);
        EXPECT_FALSE(filtered.is_card);
    }

    // tab 过滤（单 tab 与多 tabs 及不存在 tab）
    {
        const auto q_mix = make_unit_basis(0, 0.50f, 1);
        BackpackScanOptions tab_opts{};
        tab_opts.tab = "creatures"; // 大小写不敏感
        tab_opts.min_top1_cos = 0.40f;
        tab_opts.min_margin = 0.05f;
        const BackpackBankMatch m = bank.match(q_mix.data(), tab_opts);
        EXPECT_EQ(m.top1_index, 1);
        EXPECT_EQ(m.canonical_name, "鲈鱼");
        EXPECT_EQ(m.confidence, BackpackMatchConfidence::High);

        BackpackScanOptions missing_tab{};
        missing_tab.tab = "NonExistentTab";
        const BackpackBankMatch m_none = bank.match(q_mix.data(), missing_tab);
        EXPECT_EQ(m_none.top1_index, -1);
        EXPECT_EQ(m_none.confidence, BackpackMatchConfidence::Uncertain);
    }

    // 4. 兼容花朵建筑栏数组目录格式（[{"idx":0,"n":"黄百合","bud":0}, ...]）
    {
        BackpackPrototypeBank flower_bank;
        std::vector<std::array<float, 128>> frows = {make_unit_basis(10), make_unit_basis(11)};
        EXPECT_TRUE(flower_bank.load_bank_bytes(build_synthetic_bpbk(frows, R"({})")).ok());
        EXPECT_TRUE(flower_bank.load_catalog_json(R"([{"idx":0,"n":"黄百合","bud":1},{"idx":1,"n":"黄百合","bud":0}])").ok());
        EXPECT_EQ(flower_bank.entry(0)->canonical_name, "黄百合");
        EXPECT_EQ(flower_bank.entry(1)->item_id, 1);
    }
}

PETIT_TEST(test_rarity_mapping_state_sigmoid_and_crop_helpers) {
    // 1. 品质 0..4 严格 1:1 映射 + softmax 概率归一 + 数值稳定
    const std::array<BackpackItemRarity, 5> kExpectedRarities = {
        BackpackItemRarity::Normal,
        BackpackItemRarity::Blue,
        BackpackItemRarity::Purple,
        BackpackItemRarity::Gold,
        BackpackItemRarity::Radiant,
    };
    const auto unit_emb = make_unit_basis(5);
    for (int idx = 0; idx < 5; ++idx) {
        std::array<float, 5> q_logits = {-2.0f, -2.0f, -2.0f, -2.0f, -2.0f};
        q_logits[static_cast<std::size_t>(idx)] = 100.0f; // 大数偏移验 softmax 数值稳定不溢出
        const std::array<float, 4> s_logits = {4.0f, -4.0f, 0.0f, 2.0f};
        BackpackSlotEmbedding out{};
        EXPECT_TRUE(BackpackItemRecognizer::parse_outputs(unit_emb, q_logits, s_logits, out));
        EXPECT_EQ(out.rarity, kExpectedRarities[static_cast<std::size_t>(idx)]);
        float psum = 0.0f;
        for (float p : out.rarity_probs) psum += p;
        EXPECT_NEAR(psum, 1.0f, 1e-5);
        EXPECT_TRUE(out.rarity_probs[static_cast<std::size_t>(idx)] > 0.99f);
        EXPECT_TRUE(out.state.selected_prob > 0.98f);
        EXPECT_TRUE(out.state.cooldown_prob < 0.02f);
        EXPECT_NEAR(out.state.new_badge_prob, 0.5f, 1e-5);
        EXPECT_NEAR(out.state.special_badge_prob, 1.0f / (1.0f + std::exp(-2.0f)), 1e-5);
    }

    // 2. 拒绝 NaN / Inf / 退化零范数 / 过短输出
    {
        std::array<float, 128> zero_emb{};
        std::array<float, 5> q = {0, 0, 0, 0, 0};
        std::array<float, 4> s = {0, 0, 0, 0};
        BackpackSlotEmbedding out{};
        EXPECT_FALSE(BackpackItemRecognizer::parse_outputs(zero_emb, q, s, out));

        auto nan_emb = unit_emb;
        nan_emb[7] = std::numeric_limits<float>::quiet_NaN();
        EXPECT_FALSE(BackpackItemRecognizer::parse_outputs(nan_emb, q, s, out));

        auto inf_q = q;
        inf_q[2] = std::numeric_limits<float>::infinity();
        EXPECT_FALSE(BackpackItemRecognizer::parse_outputs(unit_emb, inf_q, s, out));

        EXPECT_FALSE(BackpackItemRecognizer::parse_outputs(
            std::span<const float>(unit_emb.data(), 64u), q, s, out));
    }

    // 3. make_square_icon_crop 几何校验（格连卖鱼高格、菜谱卡、方格与越界保护）
    {
        const Rect glen = BackpackItemRecognizer::make_square_icon_crop(Rect{100, 200, 79, 122}, 0.38, 0.92);
        EXPECT_EQ(glen.w, glen.h);
        EXPECT_EQ(glen.w, 73);
        EXPECT_TRUE(glen.x >= 100 && glen.right() <= 179);
        EXPECT_TRUE(glen.y >= 200 && glen.bottom() <= 322);

        const Rect recipe = BackpackItemRecognizer::make_square_icon_crop(Rect{0, 0, 120, 142}, 0.40, 0.80);
        EXPECT_EQ(recipe.w, 96);
        EXPECT_EQ(recipe.h, 96);

        const Rect empty = BackpackItemRecognizer::make_square_icon_crop(Rect{10, 10, 0, 80});
        EXPECT_TRUE(empty.empty());
    }

    // 4. 空格预检：均匀底色判空，绘制物品图案判非空
    {
        const Image frame = make_textured_slot_frame(200, 100, /*draw_icon_in_first_slot=*/true);
        EXPECT_FALSE(BackpackItemRecognizer::is_slot_likely_empty(frame.view(), Rect{10, 10, 80, 80}));
        EXPECT_TRUE(BackpackItemRecognizer::is_slot_likely_empty(frame.view(), Rect{110, 10, 80, 80}));
    }
}

PETIT_TEST(test_circuit_breaker_tripping_reset_and_scan_slots_empty_skip) {
    BackpackPrototypeBank bank;
    std::vector<std::array<float, 128>> rows = {make_unit_basis(0), make_unit_basis(1)};
    EXPECT_TRUE(bank.load_bank_bytes(build_synthetic_bpbk(rows, R"({"template_ids":["a","b"],"item_ids":[1,2]})")).ok());
    EXPECT_TRUE(bank.load_catalog_json(
                    R"({"version":1,"items":[{"id":1,"n":"苹果","t":"Planting","c":0},{"id":2,"n":"鲈鱼","t":"Creatures","c":0}]})")
                    .ok());

    BackpackItemRecognizer rec;
    rec.set_bank(std::move(bank));

    const Image frame = make_textured_slot_frame(200, 100, /*draw_icon_in_first_slot=*/true);
    const Rect filled_roi{10, 10, 80, 80};
    const Rect empty_roi{110, 10, 80, 80};

    int infer_calls = 0;
    int fail_mode = 0; // 0=ok, 1=return false, 2=NaN output, 3=zero norm
    rec.set_infer_hook_for_test([&](const float* /*in*/,
                                    std::vector<float>& emb,
                                    std::vector<float>& quality,
                                    std::vector<float>& state,
                                    std::string& err) -> bool {
        ++infer_calls;
        if (fail_mode == 1) {
            err = "simulated backend error";
            return false;
        }
        emb.assign(128u, 0.0f);
        if (fail_mode == 2) {
            emb[0] = std::numeric_limits<float>::quiet_NaN();
        } else if (fail_mode == 3) {
            // 零范数向量 -> parse_outputs 拒绝
        } else {
            emb[0] = 1.0f;
        }
        quality = {-1.0f, -1.0f, 5.0f, -1.0f, -1.0f}; // Purple (2)
        state = {3.0f, -3.0f, -3.0f, 3.0f};
        return true;
    });

    // 1. scan_slots 对空格直接短路不调神经网络，对非空格正常分类
    const auto scan_res = rec.scan_slots(frame.view(), {filled_roi, empty_roi});
    EXPECT_TRUE(scan_res.has_value());
    EXPECT_EQ(scan_res->size(), 2u);
    EXPECT_EQ(infer_calls, 1); // 空格未调用推理！
    EXPECT_EQ((*scan_res)[0].confidence, BackpackMatchConfidence::High);
    EXPECT_EQ((*scan_res)[0].canonical_name, "苹果");
    EXPECT_EQ((*scan_res)[0].rarity, BackpackItemRarity::Purple);
    EXPECT_TRUE((*scan_res)[0].state.selected_prob > 0.9f);
    EXPECT_TRUE((*scan_res)[0].state.special_badge_prob > 0.9f);
    EXPECT_EQ((*scan_res)[1].confidence, BackpackMatchConfidence::Empty);

    // 2. 连续 2 次失败后成功一次，失败计数归零不熔断
    fail_mode = 1;
    EXPECT_FALSE(rec.extract_embedding(frame.view(), filled_roi).has_value());
    EXPECT_EQ(rec.consecutive_failures(), 1);
    EXPECT_FALSE(rec.circuit_open());

    fail_mode = 2; // NaN 输出也计入失败
    EXPECT_FALSE(rec.extract_embedding(frame.view(), filled_roi).has_value());
    EXPECT_EQ(rec.consecutive_failures(), 2);
    EXPECT_FALSE(rec.circuit_open());

    fail_mode = 0;
    EXPECT_TRUE(rec.extract_embedding(frame.view(), filled_roi).has_value());
    EXPECT_EQ(rec.consecutive_failures(), 0);
    EXPECT_FALSE(rec.circuit_open());

    // 3. 连续 3 次失败（后端错误 + NaN + 零范数）触发熔断，第 4 次不再调用后端直接返回 nullopt
    const int calls_before_trip = infer_calls;
    fail_mode = 1;
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    fail_mode = 2;
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    fail_mode = 3;
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_EQ(rec.consecutive_failures(), 3);
    EXPECT_TRUE(rec.circuit_open());
    EXPECT_EQ(infer_calls, calls_before_trip + 3);

    fail_mode = 0;
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_FALSE(rec.scan_slots(frame.view(), {filled_roi}).has_value());
    EXPECT_EQ(infer_calls, calls_before_trip + 3); // 熔断后零推理调用

    // 4. reset_circuit_breaker 恢复可用
    rec.reset_circuit_breaker();
    EXPECT_FALSE(rec.circuit_open());
    EXPECT_EQ(rec.consecutive_failures(), 0);
    const auto recovered = rec.classify_crop(frame.view(), filled_roi);
    EXPECT_TRUE(recovered.has_value());
    EXPECT_EQ(recovered->canonical_name, "苹果");

    // 5. VisionTelemetryObserver 联动校验：默认关闭零记录，开启后记录 ModelId::BackpackItem 分类事件
    petit::perception::onnx::VisionTelemetryObserver obs;
    double now_s = 100.0;
    std::vector<std::string> emitted;
    obs.set_clock(&read_test_clock, &now_s);
    obs.set_emitter(petit::common::ProtocolEmitter([&](std::string_view line) { emitted.emplace_back(line); }));
    rec.set_telemetry_observer(&obs);

    EXPECT_FALSE(obs.is_enabled());
    EXPECT_TRUE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_EQ(obs.stats(ModelId::BackpackItem).observed_count, std::uint64_t{0});
    EXPECT_TRUE(emitted.empty());

    obs.set_enabled(true);
    EXPECT_TRUE(rec.classify_crop(frame.view(), filled_roi).has_value());
    now_s += 80.0;
    EXPECT_TRUE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_EQ(obs.stats(ModelId::BackpackItem).observed_count, std::uint64_t{2});
    EXPECT_FALSE(emitted.empty());
    {
        const std::string& last_line = emitted.back();
        EXPECT_TRUE(last_line.find("model:backpack_item|var:mobile_exp|reason:uniform") != std::string::npos);
        const auto parsed = petit::parse_json(std::string_view(last_line).substr(std::string_view("@@PETIT:SHOT@@ ").size()));
        EXPECT_TRUE(parsed.ok());
        EXPECT_EQ(parsed.value.find("event")->as_string(), std::string("backpack"));
        const auto* meta = parsed.value.find("meta");
        EXPECT_TRUE(meta != nullptr && meta->is_object());
        EXPECT_EQ(meta->find("sub_source")->as_string(), std::string("backpack_bank"));
        EXPECT_EQ(meta->find("variant")->as_string(), std::string("mobile_exp"));
        EXPECT_EQ(meta->find("model_stem")->as_string(), std::string("backpack_item"));
        EXPECT_TRUE(meta->find("margin") != nullptr && meta->find("margin")->is_number());
    }

    // 6. 多格交替扫描（High）绝不误报 cls_oscillation；外部 flower_dock_bank Uncertain 触发 flower_uncertain
    emitted.clear();
    obs.reset_state();
    now_s = 300.0;
    for (int i = 0; i < 6; ++i) {
        now_s += 0.05;
        BackpackSlotEmbedding emb_hi{};
        emb_hi.active_ep = ActiveExecutionProvider::Cpu;
        emb_hi.infer_ms = 0.8;
        BackpackBankMatch m_hi{};
        m_hi.top1_index = (i % 2 == 0) ? 0 : 1;
        m_hi.top1_cos = 0.95f;
        m_hi.margin = 0.40f;
        m_hi.confidence = BackpackMatchConfidence::High;
        rec.observe_external_bank_match(emb_hi, m_hi, "flower_dock_bank");
    }
    EXPECT_TRUE(emitted.empty());

    now_s += 0.1;
    BackpackSlotEmbedding emb_unc{};
    emb_unc.active_ep = ActiveExecutionProvider::Cpu;
    emb_unc.infer_ms = 1.2;
    BackpackBankMatch m_unc{};
    m_unc.top1_index = 14;
    m_unc.top1_cos = 0.85f;
    m_unc.margin = 0.02f;
    m_unc.confidence = BackpackMatchConfidence::Uncertain;
    rec.observe_external_bank_match(emb_unc, m_unc, "flower_dock_bank");
    EXPECT_EQ(emitted.size(), std::size_t{1});
    {
        const auto parsed = petit::parse_json(
            std::string_view(emitted[0]).substr(std::string_view("@@PETIT:SHOT@@ ").size()));
        EXPECT_TRUE(parsed.ok());
        EXPECT_EQ(parsed.value.find("event")->as_string(), std::string("backpack"));
        EXPECT_EQ(parsed.value.find("stage")->as_string(), std::string("flower_uncertain"));
        EXPECT_EQ(parsed.value.find("tag")->as_string(),
                  std::string("model:flower_dock_bank|var:mobile_exp|reason:hard"));
        const auto* meta = parsed.value.find("meta");
        EXPECT_TRUE(meta != nullptr && meta->is_object());
        EXPECT_EQ(meta->find("sub_source")->as_string(), std::string("flower_dock_bank"));
        EXPECT_EQ(meta->find("model_stem")->as_string(), std::string("flower_dock_bank"));
        EXPECT_EQ(meta->find("variant")->as_string(), std::string("mobile_exp"));
        EXPECT_NEAR(meta->find("margin")->as_double(), 0.02, 1e-4);
    }
    rec.set_telemetry_observer(nullptr);
}

PETIT_TEST(test_stats_counters_mean_margin_move_and_reset) {
    BackpackPrototypeBank bank;
    std::vector<std::array<float, 128>> rows = {make_unit_basis(0), make_unit_basis(1)};
    EXPECT_TRUE(bank.load_bank_bytes(build_synthetic_bpbk(rows, R"({"template_ids":["a","b"],"item_ids":[1,2]})")).ok());
    EXPECT_TRUE(bank.load_catalog_json(
                    R"({"version":1,"items":[{"id":1,"n":"苹果","t":"Planting","c":0},{"id":2,"n":"鲈鱼","t":"Creatures","c":0}]})")
                    .ok());

    BackpackItemRecognizer rec;
    rec.set_bank(std::move(bank));

    // 1. 初始零值校验
    {
        const BackpackRecognizerStats init_s = rec.stats();
        EXPECT_EQ(init_s.empty_count, std::uint64_t{0});
        EXPECT_EQ(init_s.high_count, std::uint64_t{0});
        EXPECT_EQ(init_s.uncertain_count, std::uint64_t{0});
        EXPECT_EQ(init_s.failure_count, std::uint64_t{0});
        EXPECT_EQ(init_s.circuit_open_trips, std::uint64_t{0});
        EXPECT_NEAR(init_s.margin_sum, 0.0, 1e-9);
        EXPECT_EQ(init_s.margin_samples, std::uint64_t{0});
        EXPECT_FALSE(init_s.circuit_open);
    }

    const Image frame = make_textured_slot_frame(200, 100, /*draw_icon_in_first_slot=*/true);
    const Rect filled_roi{10, 10, 80, 80};
    const Rect empty_roi{110, 10, 80, 80};

    // mode: 0=High (basis 0, margin=1.0), 1=Uncertain (basis 0 + 0.92*basis 1), 2=fail(false), 3=fail(NaN)
    int mode = 0;
    const auto ambiguous_vec = make_unit_basis(0, /*secondary_axis_weight=*/0.92f, /*secondary_axis=*/1);
    const double expected_ambiguous_margin = static_cast<double>(ambiguous_vec[0] - ambiguous_vec[1]);

    rec.set_infer_hook_for_test([&](const float* /*in*/,
                                    std::vector<float>& emb,
                                    std::vector<float>& quality,
                                    std::vector<float>& state,
                                    std::string& err) -> bool {
        if (mode == 2) {
            err = "backend_fail";
            return false;
        }
        emb.assign(128u, 0.0f);
        if (mode == 0) {
            emb[0] = 1.0f;
        } else if (mode == 1) {
            for (std::size_t i = 0; i < 128u; ++i) emb[i] = ambiguous_vec[i];
        } else {
            emb[0] = std::numeric_limits<float>::quiet_NaN();
        }
        quality = {3.0f, -1.0f, -1.0f, -1.0f, -1.0f};
        state = {-2.0f, -2.0f, -2.0f, -2.0f};
        return true;
    });

    // 2. 分类统计：1 Empty + 1 High (margin=1.0) + 1 Uncertain (margin≈0.0589)
    const auto p_empty = rec.classify_crop(frame.view(), empty_roi);
    EXPECT_TRUE(p_empty.has_value() && p_empty->is_empty());

    mode = 0;
    const auto p_high = rec.classify_crop(frame.view(), filled_roi);
    EXPECT_TRUE(p_high.has_value() && p_high->is_high_confidence());

    mode = 1;
    const auto p_uncertain = rec.classify_crop(frame.view(), filled_roi);
    EXPECT_TRUE(p_uncertain.has_value() && p_uncertain->confidence == BackpackMatchConfidence::Uncertain);

    {
        const BackpackRecognizerStats s = rec.stats();
        EXPECT_EQ(s.empty_count, std::uint64_t{1});
        EXPECT_EQ(s.high_count, std::uint64_t{1});
        EXPECT_EQ(s.uncertain_count, std::uint64_t{1});
        EXPECT_EQ(s.failure_count, std::uint64_t{0});
        EXPECT_EQ(s.circuit_open_trips, std::uint64_t{0});
        EXPECT_EQ(s.margin_samples, std::uint64_t{2});
        EXPECT_NEAR(s.margin_sum, 1.0 + expected_ambiguous_margin, 1e-4);
        EXPECT_NEAR(s.margin_sum / static_cast<double>(s.margin_samples),
                    (1.0 + expected_ambiguous_margin) * 0.5, 1e-4);
        EXPECT_FALSE(s.circuit_open);
    }

    // 3. 3 连败触发熔断：failure_count=3, circuit_open_trips=1, circuit_open=true；熔断后短路不再递增失败计数
    mode = 2;
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    mode = 3;
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    mode = 2;
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value()); // 已开路短路
    {
        const BackpackRecognizerStats s = rec.stats();
        EXPECT_EQ(s.failure_count, std::uint64_t{3});
        EXPECT_EQ(s.circuit_open_trips, std::uint64_t{1});
        EXPECT_TRUE(s.circuit_open);
    }

    // reset_circuit_breaker 保留历史统计，再次 3 连败跳闸计数递增到 2
    rec.reset_circuit_breaker();
    EXPECT_FALSE(rec.stats().circuit_open);
    EXPECT_EQ(rec.stats().failure_count, std::uint64_t{3});
    EXPECT_EQ(rec.stats().circuit_open_trips, std::uint64_t{1});
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_FALSE(rec.classify_crop(frame.view(), filled_roi).has_value());
    EXPECT_EQ(rec.stats().failure_count, std::uint64_t{6});
    EXPECT_EQ(rec.stats().circuit_open_trips, std::uint64_t{2});
    EXPECT_TRUE(rec.stats().circuit_open);

    // 4. 移动构造必须完整保留全部原子统计并清零源对象
    BackpackItemRecognizer moved_ctor(std::move(rec));
    {
        const BackpackRecognizerStats dst_s = moved_ctor.stats();
        EXPECT_EQ(dst_s.empty_count, std::uint64_t{1});
        EXPECT_EQ(dst_s.high_count, std::uint64_t{1});
        EXPECT_EQ(dst_s.uncertain_count, std::uint64_t{1});
        EXPECT_EQ(dst_s.failure_count, std::uint64_t{6});
        EXPECT_EQ(dst_s.circuit_open_trips, std::uint64_t{2});
        EXPECT_EQ(dst_s.margin_samples, std::uint64_t{2});
        EXPECT_NEAR(dst_s.margin_sum, 1.0 + expected_ambiguous_margin, 1e-4);
        EXPECT_TRUE(dst_s.circuit_open);

        const BackpackRecognizerStats src_s = rec.stats();
        EXPECT_EQ(src_s.empty_count, std::uint64_t{0});
        EXPECT_EQ(src_s.high_count, std::uint64_t{0});
        EXPECT_EQ(src_s.uncertain_count, std::uint64_t{0});
        EXPECT_EQ(src_s.failure_count, std::uint64_t{0});
        EXPECT_EQ(src_s.circuit_open_trips, std::uint64_t{0});
        EXPECT_EQ(src_s.margin_samples, std::uint64_t{0});
        EXPECT_NEAR(src_s.margin_sum, 0.0, 1e-9);
        EXPECT_FALSE(src_s.circuit_open);
    }

    // 5. 移动赋值必须完整保留全部原子统计并清零源对象
    BackpackItemRecognizer moved_assign;
    moved_assign = std::move(moved_ctor);
    {
        const BackpackRecognizerStats dst_s = moved_assign.stats();
        EXPECT_EQ(dst_s.empty_count, std::uint64_t{1});
        EXPECT_EQ(dst_s.high_count, std::uint64_t{1});
        EXPECT_EQ(dst_s.uncertain_count, std::uint64_t{1});
        EXPECT_EQ(dst_s.failure_count, std::uint64_t{6});
        EXPECT_EQ(dst_s.circuit_open_trips, std::uint64_t{2});
        EXPECT_EQ(dst_s.margin_samples, std::uint64_t{2});
        EXPECT_NEAR(dst_s.margin_sum, 1.0 + expected_ambiguous_margin, 1e-4);
        EXPECT_TRUE(dst_s.circuit_open);

        const BackpackRecognizerStats src_s = moved_ctor.stats();
        EXPECT_EQ(src_s.high_count, std::uint64_t{0});
        EXPECT_EQ(src_s.failure_count, std::uint64_t{0});
        EXPECT_EQ(src_s.margin_samples, std::uint64_t{0});
        EXPECT_FALSE(src_s.circuit_open);
    }

    // 6. reset() 完整清零全部统计与熔断状态
    moved_assign.reset();
    {
        const BackpackRecognizerStats reset_s = moved_assign.stats();
        EXPECT_EQ(reset_s.empty_count, std::uint64_t{0});
        EXPECT_EQ(reset_s.high_count, std::uint64_t{0});
        EXPECT_EQ(reset_s.uncertain_count, std::uint64_t{0});
        EXPECT_EQ(reset_s.failure_count, std::uint64_t{0});
        EXPECT_EQ(reset_s.circuit_open_trips, std::uint64_t{0});
        EXPECT_NEAR(reset_s.margin_sum, 0.0, 1e-9);
        EXPECT_EQ(reset_s.margin_samples, std::uint64_t{0});
        EXPECT_FALSE(reset_s.circuit_open);
    }
}

PETIT_TEST(test_model_registry_and_coastal_ai_bundle_backpack_slot) {
    // 1. 线程策略上限检查：backpack_item 封顶 4T
    EXPECT_EQ(petit::perception::onnx::default_intra_threads_for_model(ModelId::BackpackItem, 1), 1);
    EXPECT_EQ(petit::perception::onnx::default_intra_threads_for_model(ModelId::BackpackItem, 2), 2);
    EXPECT_EQ(petit::perception::onnx::default_intra_threads_for_model(ModelId::BackpackItem, 4), 4);
    EXPECT_EQ(petit::perception::onnx::default_intra_threads_for_model(ModelId::BackpackItem, 8), 4);
    EXPECT_TRUE(petit::perception::onnx::is_mobile_exp_eligible_model(ModelId::BackpackItem));
    EXPECT_TRUE(petit::perception::onnx::is_mobile_exp_only_model(ModelId::BackpackItem));
    EXPECT_EQ(petit::perception::onnx::mobile_exp_stem_for_model(ModelId::BackpackItem), "backpack_item");
    EXPECT_EQ(petit::perception::onnx::parse_model_id("backpack_item"), ModelId::BackpackItem);

    ScopedTempDir tmp("registry_slot");
    const fs::path res_root = tmp.path() / "resource";
    ResourceResolver resolver(res_root, {});

    // 2. experimental_mobile_models == false 时 backpack_item 仍常驻尝试加载：缺少 bank 时干净报告 backpack_bank_missing（不报 mobile_exp_disabled）
    {
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(8, 4);
        opts.experimental_mobile_models = false;
        opts.lazy_load = true;
        bundle.configure_lazy(resolver, opts);

        EXPECT_FALSE(bundle.ensure_backpack_item());
        EXPECT_EQ(bundle.backpack_item(), nullptr);
        const auto st = bundle.registry().status(ModelId::BackpackItem);
        EXPECT_FALSE(st.ready);
        EXPECT_FALSE(st.fell_back);
        EXPECT_EQ(st.fallback_reason, "backpack_bank_missing");
        EXPECT_TRUE(bundle.load_report().format_diag_summary().find("backpack_item=absent") != std::string::npos);
    }

    // 3. experimental_mobile_models == true 且缺少 bank：同样干净报告 backpack_bank_missing
    {
        ModelRegistry reg;
        ModelRegistryConfig cfg{};
        cfg.inference = InferenceConfig::from_cores(8, 4);
        cfg.experimental_mobile_models = true;
        reg.configure(resolver, cfg);

        const auto res = reg.ensure_loaded(ModelId::BackpackItem, 10.0);
        EXPECT_FALSE(res.ok());
        EXPECT_FALSE(reg.is_loaded(ModelId::BackpackItem));
        const auto st = reg.status(ModelId::BackpackItem);
        EXPECT_FALSE(st.ready);
        EXPECT_EQ(st.fallback_reason, "backpack_bank_missing");
    }

    // 4. bank 存在但模型文件缺失：干净报告 backpack_model_missing 并释放临时 bank
    {
        std::vector<std::array<float, 128>> rows = {make_unit_basis(0)};
        write_bytes_file(res_root / "model/mobile_exp/backpack_item_bank.bin",
                         build_synthetic_bpbk(rows, R"({"template_ids":["x"],"item_ids":[1]})"));
        ModelRegistry reg;
        ModelRegistryConfig cfg{};
        cfg.inference = InferenceConfig::from_cores(8, 4);
        cfg.experimental_mobile_models = true;
        reg.configure(resolver, cfg);

        const auto res = reg.ensure_loaded(ModelId::BackpackItem, 10.0);
        EXPECT_FALSE(res.ok());
        EXPECT_FALSE(reg.is_loaded(ModelId::BackpackItem));
        const auto st = reg.status(ModelId::BackpackItem);
        EXPECT_EQ(st.fallback_reason, "backpack_model_missing");
    }
}

PETIT_TEST(test_real_exported_model_smoke_and_fp32_int8_parity) {
    const fs::path exp_dir(R"(D:\Work\PetitMeow_Exported_Models\backpack_v31_polish\backpack_mobile_mv4_v31)");
    const fs::path bank_path = exp_dir / "backpack_mobile_mv4_v31_bank_v31_4043.bin";
    const fs::path fp32_path = exp_dir / "backpack_mobile_mv4_v31_fp32.onnx";
    const fs::path int8_path = exp_dir / "backpack_mobile_mv4_v31_int8.onnx";
    const fs::path ncnn_param = exp_dir / "backpack_mobile_mv4_v31_fp16.param";
    const fs::path ncnn_bin = exp_dir / "backpack_mobile_mv4_v31_fp16.bin";

    if (!fs::is_regular_file(bank_path) || !fs::is_regular_file(fp32_path) || !fs::is_regular_file(int8_path)) {
        std::cout << "[test_backpack_item_recognizer] skipping real-file smoke test (exported model dir absent)\n";
        return;
    }

    // 1. 真实 4,043 类 BPBK 二进制库完整校验
    BackpackPrototypeBank real_bank;
    const auto bank_res = real_bank.load_bank_file(bank_path);
    EXPECT_TRUE(bank_res.ok());
    EXPECT_EQ(real_bank.num_classes(), 4043);
    EXPECT_EQ(real_bank.entry(0)->item_id, 10053);
    EXPECT_EQ(real_bank.entry(0)->template_id, "q0_10010_coin_s");
    // 抽检原型库自匹配余弦为 1.0
    const auto self_match = real_bank.match(real_bank.prototype_row(42));
    EXPECT_EQ(self_match.top1_index, 42);
    EXPECT_NEAR(self_match.top1_cos, 1.0f, 1e-4);

    if (!petit::OrtRuntime::instance().available()) {
        std::cout << "[test_backpack_item_recognizer] skipping ORT inference parity (OrtRuntime unavailable)\n";
        return;
    }

    // 2. 真实 FP32 与 INT8 ONNX 双模型单次前向三头输出与余弦一致性校验（cos >= 0.95）
    //    若宿主机 ORT 为 1.17.x 且原始导出文件含未使用的 ai.onnx.ml opset 5，在临时目录剥离冗余 opset_import 后加载验证。
    ScopedTempDir stage("real_e2e");
    fs::path eff_fp32_path = fp32_path;
    fs::path eff_int8_path = int8_path;

    BackpackItemRecognizer rec_fp32;
    BackpackItemRecognizer rec_int8;
    std::string err_fp32;
    std::string err_int8;
    bool ok_fp32 = rec_fp32.load_onnx(eff_fp32_path, 2, &err_fp32, InferenceEp::Cpu);
    if (!ok_fp32 && err_fp32.find("ai.onnx.ml") != std::string::npos) {
        eff_fp32_path = stage.path() / "stripped_fp32.onnx";
        EXPECT_TRUE(copy_onnx_stripping_unused_opsets(fp32_path, eff_fp32_path));
        ok_fp32 = rec_fp32.load_onnx(eff_fp32_path, 2, &err_fp32, InferenceEp::Cpu);
    }
    bool ok_int8 = rec_int8.load_onnx(eff_int8_path, 2, &err_int8, InferenceEp::Cpu);
    if (!ok_int8 && err_int8.find("ai.onnx.ml") != std::string::npos) {
        eff_int8_path = stage.path() / "stripped_int8.onnx";
        EXPECT_TRUE(copy_onnx_stripping_unused_opsets(int8_path, eff_int8_path));
        ok_int8 = rec_int8.load_onnx(eff_int8_path, 2, &err_int8, InferenceEp::Cpu);
    }
    if (!ok_fp32) {
        std::cerr << "[diag] ort_version=" << petit::OrtRuntime::instance().version_string()
                  << " load_onnx(fp32) err=" << err_fp32 << "\n";
    }
    if (!ok_int8) {
        std::cerr << "[diag] ort_version=" << petit::OrtRuntime::instance().version_string()
                  << " load_onnx(int8) err=" << err_int8 << "\n";
    }
    EXPECT_TRUE(ok_fp32);
    EXPECT_TRUE(ok_int8);
    EXPECT_TRUE(rec_fp32.load_bank(bank_path, {}, &err_fp32));
    EXPECT_TRUE(rec_int8.load_bank(bank_path, {}, &err_int8));
    EXPECT_TRUE(rec_fp32.ready());
    EXPECT_TRUE(rec_int8.ready());

    const Image frame = make_textured_slot_frame(200, 100, /*draw_icon_in_first_slot=*/true);
    const Rect crop{10, 10, 80, 80};
    const auto emb_fp32 = rec_fp32.extract_embedding(frame.view(), crop);
    const auto emb_int8 = rec_int8.extract_embedding(frame.view(), crop);
    EXPECT_TRUE(emb_fp32.has_value());
    EXPECT_TRUE(emb_int8.has_value());

    double norm_fp32 = 0.0;
    double norm_int8 = 0.0;
    double cos_sim = 0.0;
    for (int i = 0; i < 128; ++i) {
        norm_fp32 += static_cast<double>(emb_fp32->emb[static_cast<std::size_t>(i)]) *
                     static_cast<double>(emb_fp32->emb[static_cast<std::size_t>(i)]);
        norm_int8 += static_cast<double>(emb_int8->emb[static_cast<std::size_t>(i)]) *
                     static_cast<double>(emb_int8->emb[static_cast<std::size_t>(i)]);
        cos_sim += static_cast<double>(emb_fp32->emb[static_cast<std::size_t>(i)]) *
                   static_cast<double>(emb_int8->emb[static_cast<std::size_t>(i)]);
    }
    EXPECT_NEAR(std::sqrt(norm_fp32), 1.0, 1e-4);
    EXPECT_NEAR(std::sqrt(norm_int8), 1.0, 1e-4);
    EXPECT_TRUE(cos_sim >= 0.95);
    std::cout << "[test_backpack_item_recognizer] real FP32 vs INT8 parity cos=" << cos_sim
              << " fp32_ms=" << emb_fp32->infer_ms << " int8_ms=" << emb_int8->infer_ms << "\n";

    float psum_fp32 = 0.0f;
    for (float p : emb_fp32->rarity_probs) psum_fp32 += p;
    EXPECT_NEAR(psum_fp32, 1.0f, 1e-4);
    EXPECT_TRUE(emb_fp32->state.selected_prob >= 0.0f && emb_fp32->state.selected_prob <= 1.0f);
    EXPECT_TRUE(emb_fp32->state.cooldown_prob >= 0.0f && emb_fp32->state.cooldown_prob <= 1.0f);

    // 3. 完整 CoastalAiBundle + ModelRegistry 端到端懒加载（含 NCNN->ORT 无感回退与 outcome_hook 保活时钟）
    const fs::path mob_dir = stage.path() / "resource/model/mobile_exp";
    fs::create_directories(mob_dir);
    std::error_code ec;
    fs::copy_file(bank_path, mob_dir / "backpack_item_bank.bin", fs::copy_options::overwrite_existing, ec);
    EXPECT_FALSE(ec);
    fs::copy_file(eff_int8_path, mob_dir / "backpack_item_int8.onnx", fs::copy_options::overwrite_existing, ec);
    EXPECT_FALSE(ec);
    if (fs::is_regular_file(ncnn_param) && fs::is_regular_file(ncnn_bin)) {
        fs::copy_file(ncnn_param, mob_dir / "backpack_item.ncnn.param", fs::copy_options::overwrite_existing, ec);
        fs::copy_file(ncnn_bin, mob_dir / "backpack_item.ncnn.bin", fs::copy_options::overwrite_existing, ec);
    }

    ResourceResolver stage_res(stage.path() / "resource", {});
    CoastalAiBundle bundle;
    double fake_now = 50.0;
    bundle.registry().set_clock(&read_test_clock, &fake_now);
    // 即使关闭 experimental_mobile_models，backpack_item 仍须常驻懒加载并正常推理。
    CoastalAiLoadOptions opts{};
    opts.inference = InferenceConfig::from_cores(8, 4);
    opts.inference_ep = InferenceEp::Auto;
    opts.experimental_mobile_models = false;
    opts.auto_touch_on_inference = true;
    opts.lazy_load = true;
    bundle.configure_lazy(stage_res, opts);

    const BackpackItemRecognizer* lazy_rec = bundle.backpack_item();
    EXPECT_TRUE(lazy_rec != nullptr && lazy_rec->ready());
    const auto st = bundle.registry().status(ModelId::BackpackItem);
    EXPECT_TRUE(st.ready);
    EXPECT_TRUE(st.used_mobile_exp);
    EXPECT_EQ(st.intra_threads, 4);

    fake_now = 120.0;
    const auto pred = lazy_rec->classify_crop(frame.view(), crop);
    EXPECT_TRUE(pred.has_value());
    EXPECT_TRUE(pred->class_index >= 0 && pred->class_index < 4043);
    // 推理完成通过 outcome_hook 自动刷新 last_used_s，防止长背包扫描被空闲回收误卸载
    EXPECT_NEAR(bundle.registry().last_used_s(ModelId::BackpackItem), 120.0, 1e-6);

    // 超过 idle_ttl 后安全释放
    EXPECT_EQ(bundle.release_idle(300.0, 120.0), 1u);
    EXPECT_FALSE(bundle.registry().is_loaded(ModelId::BackpackItem));
    EXPECT_FALSE(bundle.backpack_item_ai.ready());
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
    std::cout << "[test_backpack_item_recognizer] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
