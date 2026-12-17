#include "petit/task_custom_sequence.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <set>

#include "petit/json_lite.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

namespace {

constexpr int kSupportedSchemaVersion = 1;
constexpr std::size_t kMaxSteps = 64;
constexpr int kMoveMinMs = 50;
constexpr int kMoveMaxMs = 8000;
constexpr int kWaitMinMs = 50;
constexpr int kWaitMaxMs = 30000;
constexpr int kOcrTimeoutMinMs = 200;
constexpr int kOcrTimeoutMaxMs = 30000;
constexpr std::int64_t kMaxTotalDurationMs = 300000;

std::string trim_whitespace(std::string_view sv) {
    std::size_t b = 0;
    std::size_t e = sv.size();
    while (b < e) {
        const unsigned char ch = static_cast<unsigned char>(sv[b]);
        if (std::isspace(ch) != 0) {
            ++b;
            continue;
        }
        // 处理 UTF-8 全角空格 (U+3000: E3 80 80)
        if (b + 3 <= e &&
            static_cast<unsigned char>(sv[b]) == 0xE3 &&
            static_cast<unsigned char>(sv[b + 1]) == 0x80 &&
            static_cast<unsigned char>(sv[b + 2]) == 0x80) {
            b += 3;
            continue;
        }
        break;
    }
    while (e > b) {
        const unsigned char ch = static_cast<unsigned char>(sv[e - 1]);
        if (std::isspace(ch) != 0) {
            --e;
            continue;
        }
        if (e >= b + 3 &&
            static_cast<unsigned char>(sv[e - 3]) == 0xE3 &&
            static_cast<unsigned char>(sv[e - 2]) == 0x80 &&
            static_cast<unsigned char>(sv[e - 1]) == 0x80) {
            e -= 3;
            continue;
        }
        break;
    }
    return std::string(sv.substr(b, e - b));
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool is_finite_double(double v) noexcept {
    return std::isfinite(v);
}

bool read_strict_int(const JsonValue& v, int& out) noexcept {
    if (!v.is_number()) return false;
    const double d = v.as_double();
    if (!std::isfinite(d)) return false;
    const double rounded = std::round(d);
    if (std::fabs(d - rounded) > 1e-6) return false;
    if (rounded < -2147483648.0 || rounded > 2147483647.0) return false;
    out = static_cast<int>(rounded);
    return true;
}

Result<CustomNormalizedRoi> parse_roi_value(const JsonValue& v, std::string_view step_id) {
    if (!v.is_array() || v.as_array().size() != 4) {
        return Result<CustomNormalizedRoi>::failure(
            "step '" + std::string(step_id) + "' roi must be [left, top, width, height]");
    }
    const auto& arr = v.as_array();
    for (const auto& item : arr) {
        if (!item.is_number() || !is_finite_double(item.as_double())) {
            return Result<CustomNormalizedRoi>::failure(
                "step '" + std::string(step_id) + "' roi contains non-finite number");
        }
    }
    CustomNormalizedRoi r;
    r.left = arr[0].as_double();
    r.top = arr[1].as_double();
    r.width = arr[2].as_double();
    r.height = arr[3].as_double();
    if (r.left < 0.0 || r.top < 0.0 || r.width <= 0.0 || r.height <= 0.0 ||
        r.left + r.width > 1.0 + 1e-6 || r.top + r.height > 1.0 + 1e-6) {
        return Result<CustomNormalizedRoi>::failure(
            "step '" + std::string(step_id) + "' roi out of [0, 1] bounds");
    }
    return Result<CustomNormalizedRoi>::success(r);
}

Result<CustomSequenceStep> parse_step_object(const JsonValue& obj, std::size_t idx) {
    if (!obj.is_object()) {
        return Result<CustomSequenceStep>::failure(
            "step[" + std::to_string(idx) + "] must be an object");
    }
    CustomSequenceStep step;
    if (const auto* id_v = obj.find("id"); id_v && id_v->is_string()) {
        step.id = trim_whitespace(id_v->as_string());
    }
    if (step.id.empty()) {
        return Result<CustomSequenceStep>::failure(
            "step[" + std::to_string(idx) + "] missing non-empty id");
    }

    const auto* type_v = obj.find("type");
    if (!type_v || !type_v->is_string()) {
        return Result<CustomSequenceStep>::failure(
            "step '" + step.id + "' missing string type");
    }
    const std::string type_s = to_lower_ascii(trim_whitespace(type_v->as_string()));
    if (type_s == "move") {
        step.type = CustomStepType::Move;
        const auto* dir_v = obj.find("direction");
        if (!dir_v) dir_v = obj.find("dir");
        if (!dir_v || !dir_v->is_string() ||
            !parse_common_move_direction(dir_v->as_string(), step.direction) ||
            step.direction == CommonMoveDirection::Wait ||
            step.direction == CommonMoveDirection::Off) {
            return Result<CustomSequenceStep>::failure(
                "step '" + step.id + "' has invalid move direction");
        }
        const auto* dur_v = obj.find("durationMs");
        if (!dur_v) dur_v = obj.find("duration_ms");
        int dur_ms = 0;
        if (!dur_v || !read_strict_int(*dur_v, dur_ms) ||
            dur_ms < kMoveMinMs || dur_ms > kMoveMaxMs) {
            return Result<CustomSequenceStep>::failure(
                "step '" + step.id + "' move durationMs must be in [50, 8000]");
        }
        step.duration_ms = dur_ms;
        if (const auto* ang_v = obj.find("angleDeg"); ang_v && ang_v->is_number()) {
            if (!is_finite_double(ang_v->as_double())) {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' angleDeg must be finite");
            }
            step.angle_deg = ang_v->as_double();
        } else if (const auto* ang_v2 = obj.find("angle_deg"); ang_v2 && ang_v2->is_number()) {
            if (!is_finite_double(ang_v2->as_double())) {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' angle_deg must be finite");
            }
            step.angle_deg = ang_v2->as_double();
        }
        if (const auto* sp_v = obj.find("sprint"); sp_v && sp_v->is_bool()) {
            step.sprint = sp_v->as_bool();
        }
        return Result<CustomSequenceStep>::success(std::move(step));
    }

    if (type_s == "wait") {
        step.type = CustomStepType::Wait;
        const auto* dur_v = obj.find("durationMs");
        if (!dur_v) dur_v = obj.find("duration_ms");
        int dur_ms = 0;
        if (!dur_v || !read_strict_int(*dur_v, dur_ms) ||
            dur_ms < kWaitMinMs || dur_ms > kWaitMaxMs) {
            return Result<CustomSequenceStep>::failure(
                "step '" + step.id + "' wait durationMs must be in [50, 30000]");
        }
        step.duration_ms = dur_ms;
        return Result<CustomSequenceStep>::success(std::move(step));
    }

    if (type_s == "tap") {
        step.type = CustomStepType::Tap;
        const auto* u_v = obj.find("u");
        const auto* v_v = obj.find("v");
        if (!u_v || !v_v || !u_v->is_number() || !v_v->is_number()) {
            return Result<CustomSequenceStep>::failure(
                "step '" + step.id + "' tap requires numeric u and v");
        }
        const double u = u_v->as_double();
        const double v = v_v->as_double();
        if (!is_finite_double(u) || !is_finite_double(v) ||
            u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) {
            return Result<CustomSequenceStep>::failure(
                "step '" + step.id + "' tap (u, v) must be within [0, 1]");
        }
        step.u = u;
        step.v = v;
        return Result<CustomSequenceStep>::success(std::move(step));
    }

    if (type_s == "ocr_tap") {
        step.type = CustomStepType::OcrTap;
        const auto* text_v = obj.find("text");
        if (!text_v || !text_v->is_string()) {
            return Result<CustomSequenceStep>::failure(
                "step '" + step.id + "' ocr_tap requires non-empty text");
        }
        step.text = trim_whitespace(text_v->as_string());
        if (step.text.empty()) {
            return Result<CustomSequenceStep>::failure(
                "step '" + step.id + "' ocr_tap text cannot be blank");
        }
        if (const auto* match_v = obj.find("match"); match_v && match_v->is_string()) {
            const std::string m = to_lower_ascii(trim_whitespace(match_v->as_string()));
            if (m == "exact") {
                step.match_mode = CustomOcrMatchMode::Exact;
            } else if (m == "contains") {
                step.match_mode = CustomOcrMatchMode::Contains;
            } else {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' ocr_tap match must be exact or contains");
            }
        }
        if (const auto* miss_v = obj.find("onMiss"); miss_v && miss_v->is_string()) {
            const std::string om = to_lower_ascii(trim_whitespace(miss_v->as_string()));
            if (om == "stop") {
                step.on_miss = CustomOcrOnMiss::Stop;
            } else if (om == "skip") {
                step.on_miss = CustomOcrOnMiss::Skip;
            } else {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' ocr_tap onMiss must be stop or skip");
            }
        } else if (const auto* miss_v2 = obj.find("on_miss"); miss_v2 && miss_v2->is_string()) {
            const std::string om = to_lower_ascii(trim_whitespace(miss_v2->as_string()));
            if (om == "stop") {
                step.on_miss = CustomOcrOnMiss::Stop;
            } else if (om == "skip") {
                step.on_miss = CustomOcrOnMiss::Skip;
            } else {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' ocr_tap on_miss must be stop or skip");
            }
        }
        if (const auto* to_v = obj.find("timeoutMs"); to_v != nullptr) {
            int to_ms = 0;
            if (!read_strict_int(*to_v, to_ms) || to_ms < kOcrTimeoutMinMs || to_ms > kOcrTimeoutMaxMs) {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' ocr_tap timeoutMs must be in [200, 30000]");
            }
            step.timeout_ms = to_ms;
        } else if (const auto* to_v2 = obj.find("timeout_ms"); to_v2 != nullptr) {
            int to_ms = 0;
            if (!read_strict_int(*to_v2, to_ms) || to_ms < kOcrTimeoutMinMs || to_ms > kOcrTimeoutMaxMs) {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' ocr_tap timeout_ms must be in [200, 30000]");
            }
            step.timeout_ms = to_ms;
        }
        if (const auto* conf_v = obj.find("minConfidence"); conf_v != nullptr) {
            if (!conf_v->is_number() || !is_finite_double(conf_v->as_double()) ||
                conf_v->as_double() <= 0.0 || conf_v->as_double() > 1.0) {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' ocr_tap minConfidence must be in (0, 1]");
            }
            step.min_confidence = conf_v->as_double();
        } else if (const auto* conf_v2 = obj.find("min_confidence"); conf_v2 != nullptr) {
            if (!conf_v2->is_number() || !is_finite_double(conf_v2->as_double()) ||
                conf_v2->as_double() <= 0.0 || conf_v2->as_double() > 1.0) {
                return Result<CustomSequenceStep>::failure(
                    "step '" + step.id + "' ocr_tap min_confidence must be in (0, 1]");
            }
            step.min_confidence = conf_v2->as_double();
        }
        if (const auto* roi_v = obj.find("roi"); roi_v != nullptr && !roi_v->is_null()) {
            auto roi_res = parse_roi_value(*roi_v, step.id);
            if (!roi_res.ok()) return Result<CustomSequenceStep>::failure(roi_res.error);
            step.roi = roi_res.value;
        }
        return Result<CustomSequenceStep>::success(std::move(step));
    }

    return Result<CustomSequenceStep>::failure(
        "step '" + step.id + "' has unsupported type '" + type_s + "'");
}

Result<bool> validate_sequence_config(const CustomSequenceConfig& cfg) {
    if (cfg.schema_version != kSupportedSchemaVersion) {
        return Result<bool>::failure(
            "unsupported schemaVersion " + std::to_string(cfg.schema_version));
    }
    if (cfg.steps.empty()) {
        return Result<bool>::failure("sequence must contain at least 1 step");
    }
    if (cfg.steps.size() > kMaxSteps) {
        return Result<bool>::failure("sequence exceeds max 64 steps");
    }
    std::set<std::string> seen_ids;
    std::int64_t total_ms = 0;
    for (const auto& step : cfg.steps) {
        if (step.id.empty()) {
            return Result<bool>::failure("step id cannot be empty");
        }
        if (!seen_ids.insert(step.id).second) {
            return Result<bool>::failure("duplicate step id '" + step.id + "'");
        }
        if (step.type == CustomStepType::Move) {
            if (step.duration_ms < kMoveMinMs || step.duration_ms > kMoveMaxMs) {
                return Result<bool>::failure("step '" + step.id + "' move duration out of range");
            }
            total_ms += step.duration_ms;
        } else if (step.type == CustomStepType::Wait) {
            if (step.duration_ms < kWaitMinMs || step.duration_ms > kWaitMaxMs) {
                return Result<bool>::failure("step '" + step.id + "' wait duration out of range");
            }
            total_ms += step.duration_ms;
        } else if (step.type == CustomStepType::Tap) {
            if (!is_finite_double(step.u) || !is_finite_double(step.v) ||
                step.u < 0.0 || step.u > 1.0 || step.v < 0.0 || step.v > 1.0) {
                return Result<bool>::failure("step '" + step.id + "' tap coordinates out of range");
            }
        } else if (step.type == CustomStepType::OcrTap) {
            if (trim_whitespace(step.text).empty()) {
                return Result<bool>::failure("step '" + step.id + "' ocr text empty");
            }
            if (step.timeout_ms < kOcrTimeoutMinMs || step.timeout_ms > kOcrTimeoutMaxMs) {
                return Result<bool>::failure("step '" + step.id + "' ocr timeout out of range");
            }
            if (!is_finite_double(step.min_confidence) ||
                step.min_confidence <= 0.0 || step.min_confidence > 1.0) {
                return Result<bool>::failure("step '" + step.id + "' ocr minConfidence out of range");
            }
            total_ms += step.timeout_ms;
        }
    }
    if (total_ms > kMaxTotalDurationMs) {
        return Result<bool>::failure("sequence total duration exceeds 300000ms limit");
    }
    if (cfg.single_step_index >= static_cast<int>(cfg.steps.size())) {
        return Result<bool>::failure("single_step_index out of range");
    }
    return Result<bool>::success(true);
}


} // namespace

const char* custom_step_outcome_to_string(CustomStepOutcome outcome) noexcept {
    switch (outcome) {
    case CustomStepOutcome::Succeeded: return "SUCCEEDED";
    case CustomStepOutcome::DryRunPreview: return "DRY_RUN_PREVIEW";
    case CustomStepOutcome::SkippedTimeout: return "SKIPPED_TIMEOUT";
    case CustomStepOutcome::TimedOut: return "TIMED_OUT";
    case CustomStepOutcome::Ambiguous: return "AMBIGUOUS";
    case CustomStepOutcome::InvalidConfig: return "INVALID_CONFIG";
    case CustomStepOutcome::DisplayGuardRejected: return "DISPLAY_GUARD_REJECTED";
    case CustomStepOutcome::OutOfBounds: return "OUT_OF_BOUNDS";
    case CustomStepOutcome::CaptureFailed: return "CAPTURE_FAILED";
    case CustomStepOutcome::OcrUnavailable: return "OCR_UNAVAILABLE";
    case CustomStepOutcome::TouchFailed: return "TOUCH_FAILED";
    case CustomStepOutcome::Stopped: return "STOPPED";
    }
    return "UNKNOWN";
}

std::optional<Point> map_normalized_content_point(double u,
                                                  double v,
                                                  const Rect& safe_rect,
                                                  int frame_w,
                                                  int frame_h) noexcept {
    if (!is_finite_double(u) || !is_finite_double(v)) return std::nullopt;
    if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) return std::nullopt;
    if (frame_w <= 0 || frame_h <= 0 || safe_rect.w <= 0 || safe_rect.h <= 0) return std::nullopt;

    const int x = safe_rect.x + static_cast<int>(std::llround(u * static_cast<double>(safe_rect.w - 1)));
    const int y = safe_rect.y + static_cast<int>(std::llround(v * static_cast<double>(safe_rect.h - 1)));
    if (x < safe_rect.x || x >= safe_rect.x + safe_rect.w ||
        y < safe_rect.y || y >= safe_rect.y + safe_rect.h ||
        x < 0 || x >= frame_w || y < 0 || y >= frame_h) {
        return std::nullopt;
    }
    return Point{x, y};
}

std::optional<Rect> map_normalized_content_roi(const CustomNormalizedRoi& roi,
                                               const Rect& safe_rect,
                                               int frame_w,
                                               int frame_h) noexcept {
    if (!is_finite_double(roi.left) || !is_finite_double(roi.top) ||
        !is_finite_double(roi.width) || !is_finite_double(roi.height)) {
        return std::nullopt;
    }
    if (roi.left < 0.0 || roi.top < 0.0 || roi.width <= 0.0 || roi.height <= 0.0 ||
        roi.left + roi.width > 1.0 + 1e-6 || roi.top + roi.height > 1.0 + 1e-6) {
        return std::nullopt;
    }
    if (frame_w <= 0 || frame_h <= 0 || safe_rect.w <= 0 || safe_rect.h <= 0) {
        return std::nullopt;
    }
    const int x = safe_rect.x + static_cast<int>(std::floor(roi.left * static_cast<double>(safe_rect.w)));
    const int y = safe_rect.y + static_cast<int>(std::floor(roi.top * static_cast<double>(safe_rect.h)));
    const int w = std::max(1, static_cast<int>(std::llround(roi.width * static_cast<double>(safe_rect.w))));
    const int h = std::max(1, static_cast<int>(std::llround(roi.height * static_cast<double>(safe_rect.h))));
    Rect mapped{x, y, w, h};
    mapped = mapped.clamped(frame_w, frame_h);
    if (mapped.empty()) return std::nullopt;
    return mapped;
}

Result<CustomSequenceConfig> CustomSequenceConfig::from_json(std::string_view json_text) {
    const std::string trimmed = trim_whitespace(json_text);
    if (trimmed.empty()) {
        return Result<CustomSequenceConfig>::failure("custom sequence json is empty");
    }

    auto parsed = parse_json(trimmed);
    if (!parsed.ok()) {
        return Result<CustomSequenceConfig>::failure("invalid json: " + parsed.error);
    }

    CustomSequenceConfig cfg;
    const JsonValue* seq_root = &parsed.value;
    JsonValue nested_storage;

    if (parsed.value.is_object()) {
        if (const auto* dry_v = parsed.value.find("dry_run"); dry_v && dry_v->is_bool()) {
            cfg.dry_run = dry_v->as_bool();
        } else if (const auto* dry_v2 = parsed.value.find("dryRun"); dry_v2 && dry_v2->is_bool()) {
            cfg.dry_run = dry_v2->as_bool();
        }
        if (const auto* vd_v = parsed.value.find("require_virtual_display"); vd_v && vd_v->is_bool()) {
            cfg.require_virtual_display = vd_v->as_bool();
        } else if (const auto* vd_v2 = parsed.value.find("requireVirtualDisplay"); vd_v2 && vd_v2->is_bool()) {
            cfg.require_virtual_display = vd_v2->as_bool();
        }
        if (const auto* did_v = parsed.value.find("display_id"); did_v != nullptr) {
            int did = -1;
            if (read_strict_int(*did_v, did)) cfg.display_id = did;
        } else if (const auto* did_v2 = parsed.value.find("displayId"); did_v2 != nullptr) {
            int did = -1;
            if (read_strict_int(*did_v2, did)) cfg.display_id = did;
        }
        if (const auto* idx_v = parsed.value.find("single_step_index"); idx_v != nullptr) {
            int idx = -1;
            if (read_strict_int(*idx_v, idx)) cfg.single_step_index = idx;
        } else if (const auto* idx_v2 = parsed.value.find("singleStepIndex"); idx_v2 != nullptr) {
            int idx = -1;
            if (read_strict_int(*idx_v2, idx)) cfg.single_step_index = idx;
        }
        if (const auto* poll_v = parsed.value.find("ocr_poll_interval_s");
            poll_v && poll_v->is_number() && is_finite_double(poll_v->as_double()) &&
            poll_v->as_double() >= 0.02 && poll_v->as_double() <= 2.0) {
            cfg.ocr_poll_interval_s = poll_v->as_double();
        }

        // 兼容 PI interface.json 注入的 steps_json 字符串字段
        const JsonValue* steps_json_v = parsed.value.find("steps_json");
        if (!steps_json_v) steps_json_v = parsed.value.find("stepsJson");
        if (steps_json_v && steps_json_v->is_string()) {
            const std::string inner_trimmed = trim_whitespace(steps_json_v->as_string());
            if (inner_trimmed.empty()) {
                return Result<CustomSequenceConfig>::failure("steps_json is empty");
            }
            auto inner_parsed = parse_json(inner_trimmed);
            if (!inner_parsed.ok()) {
                return Result<CustomSequenceConfig>::failure(
                    "invalid steps_json: " + inner_parsed.error);
            }
            nested_storage = std::move(inner_parsed.value);
            seq_root = &nested_storage;
        }
    }

    // 支持直接传入上游 #744 格式的纯移动元组数组 [["forward","1.0"], ...]
    if (seq_root->is_array()) {
        MovementStepLimits limits;
        limits.min_duration_ms = kMoveMinMs;
        limits.max_duration_ms = kMoveMaxMs;
        limits.max_steps = kMaxSteps;
        limits.max_total_ms = kMaxTotalDurationMs;
        auto mv_res = parse_common_movement_steps(seq_root->dump(), limits);
        if (!mv_res.ok()) {
            return Result<CustomSequenceConfig>::failure(mv_res.error);
        }
        for (std::size_t i = 0; i < mv_res.value.size(); ++i) {
            const auto& m = mv_res.value[i];
            CustomSequenceStep s;
            s.id = "m" + std::to_string(i + 1);
            if (m.direction == CommonMoveDirection::Wait) {
                s.type = CustomStepType::Wait;
                s.duration_ms = m.duration_ms;
            } else {
                s.type = CustomStepType::Move;
                s.direction = m.direction;
                s.duration_ms = m.duration_ms;
                s.angle_deg = m.angle_deg;
                s.sprint = m.sprint;
            }
            cfg.steps.push_back(std::move(s));
        }
    } else if (seq_root->is_object()) {
        if (const auto* sv = seq_root->find("schemaVersion"); sv != nullptr) {
            int ver = 0;
            if (!read_strict_int(*sv, ver)) {
                return Result<CustomSequenceConfig>::failure("schemaVersion must be integer");
            }
            cfg.schema_version = ver;
        }
        if (const auto* name_v = seq_root->find("name"); name_v && name_v->is_string()) {
            cfg.name = trim_whitespace(name_v->as_string());
        }
        const auto* steps_v = seq_root->find("steps");
        if (!steps_v || !steps_v->is_array()) {
            return Result<CustomSequenceConfig>::failure("sequence object missing steps array");
        }
        const auto& arr = steps_v->as_array();
        cfg.steps.reserve(arr.size());
        for (std::size_t i = 0; i < arr.size(); ++i) {
            auto st = parse_step_object(arr[i], i);
            if (!st.ok()) return Result<CustomSequenceConfig>::failure(st.error);
            cfg.steps.push_back(std::move(st.value));
        }
    } else {
        return Result<CustomSequenceConfig>::failure("custom sequence root must be object or array");
    }

    auto valid = validate_sequence_config(cfg);
    if (!valid.ok()) {
        return Result<CustomSequenceConfig>::failure(valid.error);
    }
    return Result<CustomSequenceConfig>::success(std::move(cfg));
}

Result<bool> validate_custom_sequence_config(const CustomSequenceConfig& cfg) {
    return validate_sequence_config(cfg);
}

} // namespace petit