#include "petit/tasks_v2.hpp"
#include "../task_internal.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "petit/coastal_ai.hpp"
#include "petit/common/io/atomic_file.hpp"
#include "petit/common/io/dir_quota.hpp"
#include "petit/common/vision/uid_mask.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

std::string sanitize_tag(std::string_view tag) {
    std::string out;
    for (char c : tag) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
            c == '_' || c == '-') {
            out.push_back(c);
        }
    }
    return out.empty() ? std::string("manual") : out;
}

} // namespace

// ---- PetitInspectUI（导出脱敏 PNG 诊断图 + OCR JSON 报告至 debug/inspect/，归位至 lifecycle 域） ----

InspectUiConfig InspectUiConfig::from_json(std::string_view json_text) {
    InspectUiConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    if (const auto* v = parsed.value.find("tag"); v && v->is_string() && !v->as_string().empty()) {
        cfg.tag = v->as_string();
    }
    return cfg;
}

InspectUiResult run_inspect_ui(TaskContext& ctx, const InspectUiConfig& cfg) {
    InspectUiResult res{};
    if (!ctx.frames || !ctx.mapper) {
        res.message = "缺少截屏或坐标映射依赖";
        return res;
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        res.message = "截屏失败: " + cap.error;
        return res;
    }
    const ImageView fv = cap.value.view();
    const std::string tag = sanitize_tag(cfg.tag);
    const std::int64_t stamp = ctx.clock ? static_cast<std::int64_t>(ctx.clock->now_s() * 1000.0) : 0;

    std::filesystem::path base = ctx.debug_root;
    if (base.empty()) {
        base = (ctx.resolver && !ctx.resolver->overrides_root().empty())
                   ? ctx.resolver->overrides_root().parent_path()
                   : std::filesystem::path(".");
    }
    const std::filesystem::path dir = base / "debug" / "inspect";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const std::string stem = "inspect_" + tag + "_" + std::to_string(stamp);
    res.image_path = dir / (stem + ".png");
    res.report_path = dir / (stem + ".json");

    // 仅克隆副本双区涂黑 UID（右下角 + 手机标题栏，fail-closed）写盘，保留原 fv 供后续光照/分割/OCR 无回归分析。
    Image masked = Image::from_view(fv);
    if (!common::mask_diagnostic_uid_regions(masked)) {
        res.message = "无法对诊断截图完成 UID 遮黑，已拒绝落盘";
        return res;
    }
    auto saved = nav::save_png_file(res.image_path, masked.view());
    if (!saved.ok()) {
        res.message = saved.error;
        return res;
    }

    JsonValue root = JsonValue::object();
    root.set("tag", tag);
    root.set("width", fv.width());
    root.set("height", fv.height());
    root.set("scale", ctx.mapper->scale());
    root.set("image_file", res.image_path.filename().string());
    root.set("main_hud", detail::is_main_world_hud(ctx, fv));

    const auto illum = estimate_scene_illuminant(fv);
    root.set("illuminant_cast", illuminant_cast_to_string(illum.cast));
    root.set("is_strong_sunset", illum.is_strong_sunset);

    const CoastalSegmenterAI* seg_ai =
        ctx.coastal_ai ? ctx.coastal_ai->resolve_coastal_segmenter(ctx.resolver) : nullptr;
    const CoastalSceneSegment scene = segment_coastal_scene(fv, seg_ai, ctx.mapper);
    const OceanSegmentResult& ocean = scene.ocean;
    root.set("ocean_from_onnx", scene.from_onnx);
    root.set("ocean_mode", ocean_lighting_mode_to_string(ocean.mode));
    root.set("ocean_ratio", ocean.ocean_ratio);

    JsonValue ocr_obj = JsonValue::object();
    static constexpr std::array<const char*, 7> kInspectRois = {
        "top_right_hud", "title_btn", "center_dialog", "reward_prompt",
        "phone_apps", "pickup_prompt", "center_toast",
    };
    for (const char* rname : kInspectRois) {
        const Rect r = ctx.mapper->roi(rname);
        JsonValue arr = JsonValue::array();
        for (const auto& h : detail::ocr_roi(ctx, fv, r)) {
            JsonValue item = JsonValue::object();
            item.set("text", h.text);
            item.set("score", h.score);
            JsonValue box = JsonValue::array();
            box.push_back(h.box.x);
            box.push_back(h.box.y);
            box.push_back(h.box.w);
            box.push_back(h.box.h);
            item.set("box", std::move(box));
            arr.push_back(std::move(item));
            ++res.ocr_hits_total;
        }
        ocr_obj.set(rname, std::move(arr));
    }
    root.set("ocr", std::move(ocr_obj));

    const std::string dumped = root.dump();
    std::string write_err;
    if (!common::write_file_atomic(res.report_path, dumped, common::AtomicWriteMode::Fast, &write_err)) {
        res.message = "无法写入诊断 JSON 报告: " + res.report_path.string() +
                      (write_err.empty() ? "" : (" (" + write_err + ")"));
        return res;
    }

    // 写盘后执行单层目录配额裁剪（顺带回收历史升级遗留 .bmp），保护本次落盘的图与报告。
    common::DirQuotaOptions quota{};
    quota.max_files = 60u;
    quota.max_total_bytes = 32ull * 1024ull * 1024ull;
    quota.max_age_sec = 7ll * 86400ll;
    quota.allowed_suffixes = {".png", ".bmp", ".json"};
    quota.protected_paths = {res.image_path, res.report_path};
    (void)common::prune_directory_quota(dir, quota);

    res.ok = true;
    res.message = "已保存 UI 诊断图与 OCR 报告: " + res.report_path.string();
    ctx.emit_log(res.message);
    return res;
}

} // namespace petit
