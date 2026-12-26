#include "petit/perception/onnx/mobile_exp_models.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <system_error>
#include <utility>

#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/perception/onnx/coastal_models.hpp"
#include "petit/perception/onnx/model_probe.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"

namespace petit {
namespace {

using perception::onnx::ModelDiagnostics;
using perception::onnx::OnnxScratch;
using perception::onnx::ScopedFramePerception;
using perception::onnx::tls_onnx_scratch;

constexpr std::uint64_t kMinValidOnnxBytes = 8u;

bool is_non_empty_regular_file(const std::filesystem::path& path) noexcept {
    if (path.empty()) return false;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) return false;
    const std::uintmax_t sz = std::filesystem::file_size(path, ec);
    return !ec && sz > 0u;
}

bool is_valid_onnx_file(const std::filesystem::path& path) {
    const OnnxModelDescriptor desc = inspect_onnx_model_descriptor(path);
    return desc.exists && desc.size_bytes >= kMinValidOnnxBytes && desc.has_magic_ok;
}

std::string join_mobile_exp_rel(const std::string& filename) {
    std::string out(perception::onnx::kMobileExpModelDir);
    out.push_back('/');
    out.append(filename);
    return out;
}

} // namespace

// ============================================================================
// CoastalUnifiedSegmenterAI（5 类合并轻分割，NCNN / ORT 双轨）
// ============================================================================

bool CoastalUnifiedSegmenterAI::load_ncnn(const std::filesystem::path& param_path,
                                          const std::filesystem::path& bin_path,
                                          int intra_threads,
                                          std::string* err_out) {
    ort_session_.reset();
    input_tensor_name_ = "images";
    if (!ncnn_session_.load(param_path, bin_path, intra_threads, err_out, kInputW, kInputH, 3)) {
        return false;
    }
    const std::string probed = ncnn_session_.input_name(0);
    if (!probed.empty()) {
        input_tensor_name_ = probed;
    }
    return true;
}

bool CoastalUnifiedSegmenterAI::load_onnx(const std::filesystem::path& model_path,
                                          int intra_threads,
                                          std::string* err_out,
                                          InferenceEp ep) {
    ncnn_session_.reset();
    input_tensor_name_ = "images";
    if (!ort_session_.load(model_path, intra_threads, err_out, ep)) {
        return false;
    }
    const std::string probed = ort_session_.input_name(0);
    if (!probed.empty()) {
        input_tensor_name_ = probed;
    }
    return true;
}

std::optional<CoastalUnifiedSegResult> CoastalUnifiedSegmenterAI::postprocess_5class_logits(
    const float* logits,
    int grid_w,
    int grid_h,
    int out_w,
    int out_h) {
    if (logits == nullptr || grid_w <= 0 || grid_h <= 0 || out_w <= 0 || out_h <= 0) {
        return std::nullopt;
    }

    const std::size_t plane = static_cast<std::size_t>(grid_w) * static_cast<std::size_t>(grid_h);
    const float* c0 = logits;
    const float* c1 = logits + plane;
    const float* c2 = logits + 2u * plane;
    const float* c3 = logits + 3u * plane;
    const float* c4 = logits + 4u * plane;

    Image deep_grid(grid_w, grid_h, 1, 0);
    Image shoal_grid(grid_w, grid_h, 1, 0);
    Image sand_grid(grid_w, grid_h, 1, 0);
    Image pier_grid(grid_w, grid_h, 1, 0);

    for (int y = 0; y < grid_h; ++y) {
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(grid_w);
        std::uint8_t* dr = deep_grid.row(y);
        std::uint8_t* sr = shoal_grid.row(y);
        std::uint8_t* br = sand_grid.row(y);
        std::uint8_t* pr = pier_grid.row(y);
        for (int x = 0; x < grid_w; ++x) {
            const std::size_t idx = off + static_cast<std::size_t>(x);
            const float v0 = c0[idx];
            const float v1 = c1[idx];
            const float v2 = c2[idx];
            const float v3 = c3[idx];
            const float v4 = c4[idx];
            if (!std::isfinite(v0) || !std::isfinite(v1) || !std::isfinite(v2) ||
                !std::isfinite(v3) || !std::isfinite(v4)) {
                continue;
            }
            float best_v = v0;
            std::uint8_t best_cls = kUnifiedSegOther;
            if (v1 > best_v) {
                best_v = v1;
                best_cls = kUnifiedSegDeepOcean;
            }
            if (v2 > best_v) {
                best_v = v2;
                best_cls = kUnifiedSegShallowShoal;
            }
            if (v3 > best_v) {
                best_v = v3;
                best_cls = kUnifiedSegBeachSand;
            }
            if (v4 > best_v) {
                best_cls = kUnifiedSegWoodenPier;
            }
            switch (best_cls) {
            case kUnifiedSegDeepOcean: dr[x] = 255u; break;
            case kUnifiedSegShallowShoal: sr[x] = 255u; break;
            case kUnifiedSegBeachSand: br[x] = 255u; break;
            case kUnifiedSegWoodenPier: pr[x] = 255u; break;
            case kUnifiedSegOther:
            default: break;
            }
        }
    }

    // 对 4 张前景掩膜各自执行 3x3 十字开运算去孤立噪点；开运算只缩不扩，但仍重建强互斥 class_grid 守住零重叠铁律。
    Image deep_clean = perception::onnx::morph_open_cross3_u8(deep_grid.view());
    Image shoal_clean = perception::onnx::morph_open_cross3_u8(shoal_grid.view());
    Image sand_clean = perception::onnx::morph_open_cross3_u8(sand_grid.view());
    Image pier_clean = perception::onnx::morph_open_cross3_u8(pier_grid.view());

    Image class_grid(grid_w, grid_h, 1, kUnifiedSegOther);
    std::vector<int> rx;
    std::vector<int> ry;
    perception::onnx::build_nearest_repeat_weights(grid_w, grid_h, out_w, out_h, rx, ry);

    int other_px = 0;
    int deep_px = 0;
    int shoal_px = 0;
    int sand_px = 0;
    int pier_px = 0;

    for (int y = 0; y < grid_h; ++y) {
        const int wy = ry[static_cast<std::size_t>(y)];
        std::uint8_t* dr = deep_clean.row(y);
        std::uint8_t* sr = shoal_clean.row(y);
        std::uint8_t* br = sand_clean.row(y);
        std::uint8_t* pr = pier_clean.row(y);
        std::uint8_t* cr = class_grid.row(y);
        int r_other = 0;
        int r_deep = 0;
        int r_shoal = 0;
        int r_sand = 0;
        int r_pier = 0;
        for (int x = 0; x < grid_w; ++x) {
            const int wx = rx[static_cast<std::size_t>(x)];
            if (pr[x] != 0u) {
                dr[x] = 0u;
                sr[x] = 0u;
                br[x] = 0u;
                cr[x] = kUnifiedSegWoodenPier;
                r_pier += wx;
            } else if (dr[x] != 0u) {
                sr[x] = 0u;
                br[x] = 0u;
                cr[x] = kUnifiedSegDeepOcean;
                r_deep += wx;
            } else if (sr[x] != 0u) {
                br[x] = 0u;
                cr[x] = kUnifiedSegShallowShoal;
                r_shoal += wx;
            } else if (br[x] != 0u) {
                cr[x] = kUnifiedSegBeachSand;
                r_sand += wx;
            } else {
                cr[x] = kUnifiedSegOther;
                r_other += wx;
            }
        }
        if (wy > 0) {
            other_px += r_other * wy;
            deep_px += r_deep * wy;
            shoal_px += r_shoal * wy;
            sand_px += r_sand * wy;
            pier_px += r_pier * wy;
        }
    }

    CoastalUnifiedSegResult res{};
    res.deep_ocean_mask = perception::onnx::upsample_nearest_u8(deep_clean.view(), out_w, out_h);
    res.shallow_shoal_mask = perception::onnx::upsample_nearest_u8(shoal_clean.view(), out_w, out_h);
    res.beach_sand_mask = perception::onnx::upsample_nearest_u8(sand_clean.view(), out_w, out_h);
    res.wooden_pier_mask = perception::onnx::upsample_nearest_u8(pier_clean.view(), out_w, out_h);
    res.class_mask = perception::onnx::upsample_nearest_u8(class_grid.view(), out_w, out_h);
    res.grid_width = grid_w;
    res.grid_height = grid_h;
    const double total = static_cast<double>(out_w) * static_cast<double>(out_h);
    res.other_ratio = static_cast<double>(other_px) / total;
    res.deep_ocean_ratio = static_cast<double>(deep_px) / total;
    res.shallow_shoal_ratio = static_cast<double>(shoal_px) / total;
    res.beach_sand_ratio = static_cast<double>(sand_px) / total;
    res.wooden_pier_ratio = static_cast<double>(pier_px) / total;
    res.from_model = true;
    return res;
}

Result<CoastalUnifiedSegResult> CoastalUnifiedSegmenterAI::segment_result(const ImageView& bgr_frame,
                                                                          int out_w,
                                                                          int out_h) const {
    if (!ready()) {
        return Result<CoastalUnifiedSegResult>::failure(ErrorCode::ModelLoadFailed, "coastal_unified_seg not loaded");
    }
    if (bgr_frame.empty() || bgr_frame.channels() < 3 || out_w <= 0 || out_h <= 0) {
        return Result<CoastalUnifiedSegResult>::failure(ErrorCode::PerceptionEmptyFrame,
                                                        "invalid frame or output size");
    }

    OnnxScratch& sc = tls_onnx_scratch();
    const auto cached = ScopedFramePerception::try_get_resized_area(bgr_frame, kInputW, kInputH);
    const bool packed = cached.has_value()
                            ? perception::onnx::pack_bgr_to_nchw_rgb_into(*cached, sc.input_nchw)
                            : perception::onnx::resize_area_and_pack_nchw_into(
                                  bgr_frame, kInputW, kInputH, sc.resized_bgr, sc.input_nchw);
    if (!packed) {
        return Result<CoastalUnifiedSegResult>::failure(ErrorCode::PerceptionEmptyFrame,
                                                        "coastal_unified_seg preprocess failed");
    }

    const std::vector<int64_t> in_shape = {1, 3, kInputH, kInputW};
    const char* in_name = input_tensor_name_.empty() ? "images" : input_tensor_name_.c_str();
    double infer_ms = 0.0;
    auto rr = ncnn_session_.loaded()
                  ? ncnn_session_.run_float_into_result(
                        in_name, sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape, &infer_ms)
                  : ort_session_.run_float_into_result(
                        in_name, sc.input_nchw.data(), in_shape, "logits", sc.output_buf, sc.output_shape, &infer_ms);
    if (!rr.ok()) {
        ModelDiagnostics::instance().report_model_error("coastal_unified_seg", rr.code, rr.error);
        return Result<CoastalUnifiedSegResult>::failure(rr.code, std::move(rr.error));
    }

    int grid_h = 0;
    int grid_w = 0;
    if (sc.output_shape.size() == 4u && sc.output_shape[0] == 1 && sc.output_shape[1] == kNumClasses) {
        grid_h = static_cast<int>(sc.output_shape[2]);
        grid_w = static_cast<int>(sc.output_shape[3]);
    } else if (sc.output_shape.size() == 3u && sc.output_shape[0] == kNumClasses) {
        grid_h = static_cast<int>(sc.output_shape[1]);
        grid_w = static_cast<int>(sc.output_shape[2]);
    } else {
        ModelDiagnostics::instance().report_model_error("coastal_unified_seg",
                                                        ErrorCode::ModelShapeMismatch,
                                                        "bad 5-class output shape");
        return Result<CoastalUnifiedSegResult>::failure(ErrorCode::ModelShapeMismatch,
                                                        "unexpected coastal_unified_seg output shape");
    }

    const std::size_t expected =
        static_cast<std::size_t>(kNumClasses) * static_cast<std::size_t>(grid_h) * static_cast<std::size_t>(grid_w);
    if (grid_h <= 0 || grid_w <= 0 || sc.output_buf.size() < expected) {
        ModelDiagnostics::instance().report_model_error("coastal_unified_seg",
                                                        ErrorCode::ModelShapeMismatch,
                                                        "truncated 5-class output");
        return Result<CoastalUnifiedSegResult>::failure(ErrorCode::ModelShapeMismatch,
                                                        "coastal_unified_seg output truncated");
    }

    auto res = postprocess_5class_logits(sc.output_buf.data(), grid_w, grid_h, out_w, out_h);
    if (!res.has_value()) {
        return Result<CoastalUnifiedSegResult>::failure(ErrorCode::ModelInferFailed,
                                                        "postprocess_5class_logits failed");
    }
    res->src_width = bgr_frame.width();
    res->src_height = bgr_frame.height();
    res->active_ep = active_ep();
    if (telemetry_observer_ != nullptr && telemetry_observer_->is_enabled()) {
        const auto unc = perception::onnx::VisionTelemetryObserver::compute_segmentation_uncertainty(
            sc.output_buf.data(), kNumClasses, grid_w, grid_h);
        const double fg_ratio = std::clamp(
            res->deep_ocean_ratio + res->shallow_shoal_ratio + res->beach_sand_ratio + res->wooden_pier_ratio,
            0.0, 1.0);
        telemetry_observer_->observe_segmentation(
            perception::onnx::ModelId::CoastalSeg,
            perception::onnx::SegObservation{
                fg_ratio,
                unc.mean_norm_entropy,
                unc.low_conf_ratio,
                infer_ms,
                "mobile_exp",
                "coastal_unified_seg",
                active_ep(),
            });
    }
    return Result<CoastalUnifiedSegResult>::success(std::move(*res));
}

std::optional<CoastalUnifiedSegResult> CoastalUnifiedSegmenterAI::segment(const ImageView& bgr_frame,
                                                                          int out_w,
                                                                          int out_h) const {
    auto res = segment_result(bgr_frame, out_w, out_h);
    return res.ok() ? std::optional<CoastalUnifiedSegResult>(std::move(res.value)) : std::nullopt;
}

// ============================================================================
// mobile_exp/ 路径解析与双轨加载辅助
// ============================================================================

namespace perception::onnx {

bool is_mobile_exp_eligible_model(ModelId id) noexcept {
    return id == ModelId::CoastalSeg || id == ModelId::InlandSeg ||
           id == ModelId::FishDet || id == ModelId::BackpackItem;
}

bool is_mobile_exp_only_model(ModelId id) noexcept {
    return id == ModelId::BackpackItem;
}

std::string_view mobile_exp_stem_for_model(ModelId id) noexcept {
    switch (id) {
    case ModelId::CoastalSeg: return kMobileExpCoastalUnifiedStem;
    case ModelId::InlandSeg: return kMobileExpInlandLiteStem;
    case ModelId::FishDet: return kMobileExpFishDetStem;
    case ModelId::BackpackItem: return kMobileExpBackpackItemStem;
    default: return {};
    }
}

bool mobile_exp_prefers_ort_first(InferenceEp ep, bool is_arm64) noexcept {
    switch (ep) {
    case InferenceEp::Cpu:
        return true;
    case InferenceEp::Ncnn:
        return false;
    case InferenceEp::Auto:
        return !is_arm64;
    }
    return !is_arm64;
}

std::optional<MobileExpNcnnPair> resolve_mobile_exp_ncnn_pair(const ResourceResolver& resolver,
                                                              std::string_view stem) {
    if (stem.empty()) {
        return std::nullopt;
    }
    const std::string s(stem);
    const std::pair<std::string, std::string> patterns[] = {
        {s + ".ncnn.param", s + ".ncnn.bin"},
        {s + ".param", s + ".bin"},
    };
    for (const auto& [param_name, bin_name] : patterns) {
        const std::string param_rel = join_mobile_exp_rel(param_name);
        const std::string bin_rel = join_mobile_exp_rel(bin_name);
        const auto param_path = resolver.resolve_model(param_rel);
        const auto bin_path = resolver.resolve_model(bin_rel);
        if (!param_path.has_value() || !bin_path.has_value()) {
            continue;
        }
        // 要求 .param 与 .bin 来自同一目录，防止 overlay 与 base 目录跨版本单文件混搭。
        if (param_path->parent_path() != bin_path->parent_path()) {
            continue;
        }
        if (!is_non_empty_regular_file(*param_path) || !is_non_empty_regular_file(*bin_path)) {
            continue;
        }
        MobileExpNcnnPair pair{};
        pair.param_path = *param_path;
        pair.bin_path = *bin_path;
        pair.filename = param_name;
        pair.rel_path = param_rel;
        return pair;
    }
    return std::nullopt;
}

std::vector<MobileExpOnnxCandidate> resolve_mobile_exp_onnx_candidates(const ResourceResolver& resolver,
                                                                       std::string_view stem,
                                                                       std::string* corrupt_reason_out) {
    std::vector<MobileExpOnnxCandidate> out;
    if (stem.empty()) {
        return out;
    }
    const std::string s(stem);
    const std::pair<std::string, ModelPrecision> patterns[] = {
        {s + "_int8.onnx", ModelPrecision::Int8},
        {s + ".onnx", ModelPrecision::Fp32},
    };
    for (const auto& [fname, prec] : patterns) {
        const std::string rel = join_mobile_exp_rel(fname);
        const auto path = resolver.resolve_model(rel);
        if (!path.has_value()) {
            continue;
        }
        if (is_valid_onnx_file(*path)) {
            MobileExpOnnxCandidate cand{};
            cand.path = *path;
            cand.filename = fname;
            cand.rel_path = rel;
            cand.resolved = prec;
            out.push_back(std::move(cand));
        } else if (corrupt_reason_out != nullptr && corrupt_reason_out->empty()) {
            *corrupt_reason_out = "mobile_exp_onnx_corrupt:" + fname;
        }
    }
    return out;
}

MobileExpLoadOutcome try_load_mobile_exp_slot(ModelId id,
                                              const MobileExpSlotTargets& targets,
                                              const ResourceResolver& resolver,
                                              int intra_threads,
                                              InferenceEp ep,
                                              std::vector<std::string>* diag_warnings,
                                              bool is_arm64) {
    MobileExpLoadOutcome out{};
    const std::string_view stem = mobile_exp_stem_for_model(id);
    if (stem.empty()) {
        return out;
    }

    auto append_detail = [&](std::string_view part) {
        if (part.empty()) return;
        if (!out.detail.empty()) out.detail += "; ";
        out.detail.append(part);
    };

    // BackpackItem 强依赖原型库 backpack_item_bank.bin（可选伴随 backpack_item_catalog.json）；
    // 先校验并加载原型库，缺失或损坏时立刻返回，避免白白冷加载神经网络会话。
    if (id == ModelId::BackpackItem) {
        if (targets.backpack_item == nullptr) {
            out.fallback_reason = "backpack_target_null";
            append_detail("backpack_item slot unbound");
            return out;
        }
        const std::string bank_rel = join_mobile_exp_rel(std::string(kMobileExpBackpackBankFilename));
        const auto bank_path = resolver.resolve_model(bank_rel);
        if (!bank_path.has_value() || !is_non_empty_regular_file(*bank_path)) {
            targets.backpack_item->reset();
            out.fallback_reason = "backpack_bank_missing";
            append_detail("backpack_bank_missing:" + bank_rel);
            return out;
        }
        const std::string cat_rel = join_mobile_exp_rel(std::string(kMobileExpBackpackCatalogFilename));
        const auto cat_path_opt = resolver.resolve_model(cat_rel);
        const std::filesystem::path cat_path =
            (cat_path_opt.has_value() && is_non_empty_regular_file(*cat_path_opt))
                ? *cat_path_opt
                : std::filesystem::path{};
        std::string bank_err;
        if (!targets.backpack_item->load_bank(*bank_path, cat_path, &bank_err)) {
            targets.backpack_item->reset();
            out.fallback_reason = "backpack_bank_invalid";
            append_detail("backpack_bank_invalid: " + (bank_err.empty() ? std::string("load_failed") : bank_err));
            return out;
        }
    }

    bool ncnn_tried_and_failed = false;
    std::string ncnn_fail_reason;
    bool ort_tried_and_failed = false;
    std::string ort_fail_reason;

    auto try_ncnn = [&]() -> bool {
        const auto pair = resolve_mobile_exp_ncnn_pair(resolver, stem);
        if (!pair.has_value()) {
            append_detail("ncnn_missing:" + std::string(stem));
            return false;
        }
        const auto t0 = std::chrono::steady_clock::now();
        std::string err;
        bool ok = false;
        ActiveExecutionProvider actual_ep = ActiveExecutionProvider::Ncnn;
        switch (id) {
        case ModelId::CoastalSeg:
            if (targets.coastal_seg != nullptr) {
                ok = targets.coastal_seg->load_unified_ncnn(pair->param_path, pair->bin_path, intra_threads, &err);
                actual_ep = targets.coastal_seg->active_ep();
            }
            break;
        case ModelId::InlandSeg:
            if (targets.inland_seg != nullptr) {
                ok = targets.inland_seg->load_ncnn(pair->param_path, pair->bin_path, intra_threads, &err);
                actual_ep = targets.inland_seg->active_ep();
            }
            break;
        case ModelId::FishDet:
            if (targets.fish_det != nullptr) {
                ok = targets.fish_det->load_ncnn(
                    pair->param_path, pair->bin_path, intra_threads, &err, /*expected_w=*/480, /*expected_h=*/288);
                actual_ep = targets.fish_det->active_ep();
            }
            break;
        case ModelId::BackpackItem:
            if (targets.backpack_item != nullptr) {
                ok = targets.backpack_item->load_ncnn(pair->param_path, pair->bin_path, intra_threads, &err);
                actual_ep = targets.backpack_item->active_ep();
            }
            break;
        default:
            break;
        }
        const double sess_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ok) {
            out.loaded = true;
            out.active_ep = actual_ep;
            out.resolved = ModelPrecision::Auto;
            out.filename = pair->filename;
            out.rel_path = pair->rel_path;
            out.session_ms = sess_ms;
            if (ort_tried_and_failed) {
                out.fell_back = true;
                out.fallback_reason = "ort_fallback_to_ncnn";
                if (diag_warnings != nullptr) {
                    diag_warnings->push_back(std::string(stem) + " ORT 不可用(" + ort_fail_reason +
                                             ")，已无感回退 " + pair->filename);
                }
                ModelDiagnostics::emit_ep_fallback(
                    ModelDiagnostics::instance().emitter_copy(),
                    stem,
                    ep,
                    actual_ep,
                    "ort_to_ncnn:" + sanitize_and_truncate_ep_error(ort_fail_reason, 160u));
            }
            return true;
        }
        ncnn_tried_and_failed = true;
        ncnn_fail_reason = err.empty() ? "ncnn_load_failed" : err;
        append_detail("ncnn(" + pair->filename + "): " + ncnn_fail_reason);
        return false;
    };

    auto try_ort = [&]() -> bool {
        std::string corrupt_reason;
        const auto onnx_cands = resolve_mobile_exp_onnx_candidates(resolver, stem, &corrupt_reason);
        if (!corrupt_reason.empty()) {
            append_detail(corrupt_reason);
            ort_tried_and_failed = true;
            if (ort_fail_reason.empty()) {
                ort_fail_reason = corrupt_reason;
            }
        }
        for (const auto& cand : onnx_cands) {
            const auto t0 = std::chrono::steady_clock::now();
            std::string err;
            bool ok = false;
            ActiveExecutionProvider actual_ep = ActiveExecutionProvider::Cpu;
            switch (id) {
            case ModelId::CoastalSeg:
                if (targets.coastal_seg != nullptr) {
                    ok = targets.coastal_seg->load_unified_onnx(cand.path, intra_threads, &err, ep);
                    actual_ep = targets.coastal_seg->active_ep();
                }
                break;
            case ModelId::InlandSeg:
                if (targets.inland_seg != nullptr) {
                    ok = targets.inland_seg->load(cand.path, intra_threads, &err, ep);
                    if (ok) {
                        targets.inland_seg->set_mobile_exp_loaded(true);
                    }
                    actual_ep = targets.inland_seg->active_ep();
                }
                break;
            case ModelId::FishDet:
                if (targets.fish_det != nullptr) {
                    ok = targets.fish_det->load(cand.path, intra_threads, &err, ep);
                    if (ok) {
                        targets.fish_det->set_mobile_exp_loaded(true);
                    }
                    actual_ep = targets.fish_det->active_ep();
                }
                break;
            case ModelId::BackpackItem:
                if (targets.backpack_item != nullptr) {
                    ok = targets.backpack_item->load_onnx(cand.path, intra_threads, &err, ep);
                    actual_ep = targets.backpack_item->active_ep();
                }
                break;
            default:
                break;
            }
            const double sess_ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (ok) {
                out.loaded = true;
                out.active_ep = actual_ep;
                out.resolved = cand.resolved;
                out.filename = cand.filename;
                out.rel_path = cand.rel_path;
                out.session_ms = sess_ms;
                if (ncnn_tried_and_failed) {
                    out.fell_back = true;
                    out.fallback_reason = "ncnn_fallback_to_ort";
                    if (diag_warnings != nullptr) {
                        diag_warnings->push_back(std::string(stem) + " NCNN 不可用(" + ncnn_fail_reason +
                                                 ")，已无感回退 " + cand.filename);
                    }
                    ModelDiagnostics::emit_ep_fallback(
                        ModelDiagnostics::instance().emitter_copy(),
                        stem,
                        ep,
                        actual_ep,
                        "ncnn_to_ort:" + sanitize_and_truncate_ep_error(ncnn_fail_reason, 160u));
                }
                return true;
            }
            const std::string err_msg = err.empty() ? std::string("load_failed") : err;
            ort_tried_and_failed = true;
            if (ort_fail_reason.empty()) {
                ort_fail_reason = err_msg;
            }
            append_detail("ort(" + cand.filename + "): " + err_msg);
        }
        if (onnx_cands.empty()) {
            append_detail("mobile_exp_onnx_missing:" + std::string(stem));
        }
        return false;
    };

    const bool allow_ncnn = (ep != InferenceEp::Cpu);
    if (mobile_exp_prefers_ort_first(ep, is_arm64)) {
        if (try_ort()) {
            return out;
        }
        if (allow_ncnn && try_ncnn()) {
            return out;
        }
    } else {
        if (allow_ncnn && try_ncnn()) {
            return out;
        }
        if (try_ort()) {
            return out;
        }
    }

    if (id == ModelId::BackpackItem && targets.backpack_item != nullptr) {
        // 模型双轨均未加载时顺带释放已预载原型库，避免常驻 ~2MB 孤立内存。
        targets.backpack_item->reset();
        if (out.fallback_reason.empty()) {
            out.fallback_reason = "backpack_model_missing";
        }
    }
    return out;
}

} // namespace perception::onnx

} // namespace petit
