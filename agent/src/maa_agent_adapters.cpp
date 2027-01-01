#include "petit/maa_agent_adapters.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/frame_stamp.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/model_registry.hpp"

namespace petit::agent_rt {

namespace {

std::string fetch_reco_detail_json(const MaaApiTable& api, MaaTasker* tasker, MaaRecoId rid) {
    if (!tasker || rid == MaaInvalidId) return {};
    MaaStringBuffer* detail_buf = api.StringBufferCreate();
    if (!detail_buf) return {};
    MaaBool hit = 0;
    const MaaBool got = api.TaskerGetRecognitionDetail(
        tasker, rid, nullptr, nullptr, &hit, nullptr, detail_buf, nullptr, nullptr);
    std::string detail_json;
    if (got && !api.StringBufferIsEmpty(detail_buf)) {
        detail_json.assign(api.StringBufferGet(detail_buf),
                           static_cast<std::size_t>(api.StringBufferSize(detail_buf)));
    }
    api.StringBufferDestroy(detail_buf);
    return detail_json;
}

MaaImageBuffer* make_cv8uc3_buffer(const MaaApiTable& api, const petit::ImageView& bgr) {
    if (bgr.empty() || bgr.channels() != 3 || bgr.stride() != bgr.width() * 3) return nullptr;
    MaaImageBuffer* img_buf = api.ImageBufferCreate();
    if (!img_buf) return nullptr;
    constexpr int32_t kCv8UC3 = 16;
    api.ImageBufferSetRawData(img_buf,
                              const_cast<std::uint8_t*>(bgr.data()),
                              bgr.width(),
                              bgr.height(),
                              kCv8UC3);
    return img_buf;
}

} // namespace

double SystemClock::now_s() const {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration<double>(now).count();
}

void SystemClock::sleep_s(double seconds) {
    if (seconds <= 0.0) return;
    PETIT_OP_SPAN(petit::common::OpCategory::SleepWait, "sleep");
    double remaining = seconds;
    while (remaining > 0.0 && !(rt_ && rt_->is_stop_requested())) {
        const double slice = std::min(remaining, 0.05);
        std::this_thread::sleep_for(std::chrono::duration<double>(slice));
        remaining -= slice;
    }
}

bool MaaTouchBackend::touch_down(int contact, int x, int y, int pressure) {
    petit::common::ScopedOpSpan op_span(petit::common::OpCategory::Touch, "touch");
    if (!ctrl_) {
        op_span.mark_error();
        return false;
    }
    const MaaCtrlId id = api_.ControllerPostTouchDown(ctrl_, contact, x, y, pressure);
    const bool ok = id != MaaInvalidId && api_.ControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    if (!ok) op_span.mark_error();
    return ok;
}

bool MaaTouchBackend::touch_move(int contact, int x, int y, int pressure) {
    petit::common::ScopedOpSpan op_span(petit::common::OpCategory::Touch, "touch");
    if (!ctrl_) {
        op_span.mark_error();
        return false;
    }
    const MaaCtrlId id = api_.ControllerPostTouchMove(ctrl_, contact, x, y, pressure);
    const bool ok = id != MaaInvalidId && api_.ControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    if (!ok) op_span.mark_error();
    return ok;
}

bool MaaTouchBackend::touch_up(int contact) {
    petit::common::ScopedOpSpan op_span(petit::common::OpCategory::Touch, "touch");
    if (!ctrl_) {
        op_span.mark_error();
        return false;
    }
    const MaaCtrlId id = api_.ControllerPostTouchUp(ctrl_, contact);
    const bool ok = id != MaaInvalidId && api_.ControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    if (!ok) op_span.mark_error();
    return ok;
}

bool MaaTouchBackend::click(int x, int y, int contact, int pressure) {
    // Shizuku/Root 默认 75ms（30 FPS 稳跨 2 帧，低帧 <18 FPS 由 Android DriverClass/TapHoldPolicy 零叠加补齐）；
    // 无障碍模式由运行时按 BackendCapability.ui_tap_hold_ms (110ms) 构造透传，兼顾低帧防吞与不触发长按。
    return click_short(x, y, default_click_hold_ms_, contact, pressure);
}

bool MaaTouchBackend::click_short(int x, int y, int hold_ms, int contact, int pressure) {
    petit::common::ScopedOpSpan op_span(petit::common::OpCategory::Touch, "click");
    if (!ctrl_) {
        op_span.mark_error();
        return false;
    }
    const int safe_hold_ms = std::clamp(hold_ms, 20, 200);
    const MaaCtrlId down_id = api_.ControllerPostTouchDown(ctrl_, contact, x, y, pressure);
    if (down_id == MaaInvalidId || api_.ControllerWait(ctrl_, down_id) != MaaStatus_Succeeded) {
        op_span.mark_error();
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(safe_hold_ms));
    const MaaCtrlId up_id = api_.ControllerPostTouchUp(ctrl_, contact);
    if (up_id == MaaInvalidId || api_.ControllerWait(ctrl_, up_id) != MaaStatus_Succeeded) {
        const MaaCtrlId retry_up_id = api_.ControllerPostTouchUp(ctrl_, contact);
        if (retry_up_id != MaaInvalidId) {
            (void)api_.ControllerWait(ctrl_, retry_up_id);
        }
        op_span.mark_error();
        return false;
    }
    return true;
}

bool MaaTouchBackend::swipe(int x1, int y1, int x2, int y2, int duration_ms, int contact, int pressure) {
    petit::common::ScopedOpSpan op_span(petit::common::OpCategory::Touch, "swipe");
    if (!ctrl_) {
        op_span.mark_error();
        return false;
    }
    const MaaCtrlId id = api_.ControllerPostSwipeV2(ctrl_, x1, y1, x2, y2, duration_ms, contact, pressure);
    const bool ok = id != MaaInvalidId && api_.ControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    if (!ok) op_span.mark_error();
    return ok;
}

bool MaaTouchBackend::click_key(int keycode) {
    petit::common::ScopedOpSpan op_span(petit::common::OpCategory::Touch, "click");
    if (!ctrl_) {
        op_span.mark_error();
        return false;
    }
    const MaaCtrlId id = api_.ControllerPostClickKey(ctrl_, keycode);
    const bool ok = id != MaaInvalidId && api_.ControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    if (!ok) op_span.mark_error();
    return ok;
}

bool MaaTextInputProvider::input_text(std::string_view text) {
    if (!ctrl_ || text.empty()) return false;
    const std::string owned(text);
    const MaaCtrlId id = api_.ControllerPostInputText(ctrl_, owned.c_str());
    return id != MaaInvalidId && api_.ControllerWait(ctrl_, id) == MaaStatus_Succeeded;
}

bool MaaAppLauncher::start_app(std::string_view package_or_intent) {
    if (!ctrl_ || package_or_intent.empty()) return false;
    const std::string owned(package_or_intent);
    const MaaCtrlId id = api_.ControllerPostStartApp(ctrl_, owned.c_str());
    return id != MaaInvalidId && api_.ControllerWait(ctrl_, id) == MaaStatus_Succeeded;
}

petit::Result<petit::Image> MaaFrameSource::capture() {
    // 常规截屏热路径不请求 ControllerGetInfo，避免每帧构造并解析后立即丢弃的 FrameStamp JSON。
    return capture_raw_image(/*out_stamp=*/nullptr);
}

petit::Result<petit::StampedFrame> MaaFrameSource::capture_stamped() {
    petit::FrameStamp stamp = petit::FrameStamp::unknown();
    auto img = capture_raw_image(&stamp);
    if (!img.ok()) {
        return petit::Result<petit::StampedFrame>::failure(img.code, img.error);
    }
    return petit::Result<petit::StampedFrame>::success(
        petit::StampedFrame{std::move(img.value), stamp});
}

petit::Result<petit::Image> MaaFrameSource::capture_raw_image(petit::FrameStamp* out_stamp) {
    petit::common::ScopedOpSpan op_span(petit::common::OpCategory::Capture, "frame");
    if (!ctrl_) {
        op_span.mark_error();
        return petit::Result<petit::Image>::failure("MaaController 为空");
    }
    const MaaCtrlId cid = api_.ControllerPostScreencap(ctrl_);
    if (cid == MaaInvalidId || api_.ControllerWait(ctrl_, cid) != MaaStatus_Succeeded) {
        if (is_stopping_fresh_ && is_stopping_fresh_()) {
            return petit::Result<petit::Image>::failure(petit::ErrorCode::TaskCancelled, "任务已停止");
        }
        op_span.mark_error();
        return petit::Result<petit::Image>::failure("MaaControllerPostScreencap 失败");
    }
    MaaImageBuffer* buf = api_.ImageBufferCreate();
    if (!buf) {
        if (is_stopping_fresh_ && is_stopping_fresh_()) {
            return petit::Result<petit::Image>::failure(petit::ErrorCode::TaskCancelled, "任务已停止");
        }
        op_span.mark_error();
        return petit::Result<petit::Image>::failure("MaaImageBufferCreate 返回空");
    }
    struct ImageBufferGuard {
        const MaaApiTable& api;
        MaaImageBuffer* handle = nullptr;
        ~ImageBufferGuard() { reset(); }
        void reset() noexcept {
            if (handle != nullptr) {
                api.ImageBufferDestroy(handle);
                handle = nullptr;
            }
        }
    } buf_guard{api_, buf};

    const MaaBool ok = api_.ControllerCachedImage(ctrl_, buf);
    if (!ok || api_.ImageBufferIsEmpty(buf)) {
        if (is_stopping_fresh_ && is_stopping_fresh_()) {
            return petit::Result<petit::Image>::failure(petit::ErrorCode::TaskCancelled, "任务已停止");
        }
        op_span.mark_error();
        return petit::Result<petit::Image>::failure("MaaControllerCachedImage 为空");
    }
    const int32_t w = api_.ImageBufferWidth(buf);
    const int32_t h = api_.ImageBufferHeight(buf);
    const int32_t c = api_.ImageBufferChannels(buf);
    const auto* raw = static_cast<const std::uint8_t*>(api_.ImageBufferGetRawData(buf));
    if (!raw || w <= 0 || h <= 0 || (c != 1 && c != 3 && c != 4)) {
        op_span.mark_error();
        return petit::Result<petit::Image>::failure(
            petit::ErrorCode::PerceptionEmptyFrame,
            "MaaImageBuffer 几何或通道数不受支持");
    }
    // 从线程安全帧缓冲池拷贝出独立值语义 Image 后立即释放 MaaImageBuffer，严禁对外暴露指向 Maa 缓冲的视图。
    petit::Image img = petit::Image::from_raw_pooled(frame_pool_, raw, w, h, c);
    buf_guard.reset();
    if (out_stamp != nullptr) {
        *out_stamp = query_controller_frame_stamp();
    }
    if (on_frame_captured_) {
        auto cb = on_frame_captured_;
        cb(img.view());
    }
    return petit::Result<petit::Image>::success(std::move(img));
}

void MaaFrameSource::flush_suppressed_logs() noexcept {
    if (!on_log_) {
        return;
    }
    try {
        const auto flushed = stale_log_limiter_.flush_suppressed(last_stale_now_s_, true);
        for (const auto& rec : flushed) {
            std::string msg = "[frame_stamp][" + rec.error_code + "] suppressed stale frame summary" +
                              petit::common::LogRateLimiter::format_suppressed_suffix(rec.suppressed_count);
            on_log_(msg);
        }
    } catch (...) {
        // 析构/收口路径禁止抛离 noexcept 函数。
        return;
    }
}

petit::Result<petit::StampedFrame> MaaFrameSource::capture_fresh(
    std::int64_t now_monotonic_ns,
    const petit::FrameFreshnessPolicy& policy) {
    auto stamped = capture_stamped();
    if (!stamped.ok()) return stamped;
    const auto verdict = petit::evaluate_frame_freshness(
        stamped.value.stamp, now_monotonic_ns, policy);
    if (!verdict.accepted()) {
        if (on_log_) {
            const double now_s = static_cast<double>(now_monotonic_ns) * 1e-9;
            last_stale_now_s_ = now_s;
            const auto dec = stale_log_limiter_.check(
                "MaaFrameSource",
                petit::ErrorCode::PerceptionStaleFrame,
                now_s);
            if (dec.emit) {
                std::string msg = "[frame_stamp][PERCEPTION_STALE_FRAME] rejecting stale frame: reason=";
                msg += petit::frame_freshness_name(verdict.status);
                msg += " gen=" + std::to_string(stamped.value.stamp.generation);
                msg += " age_ns=" + std::to_string(verdict.age_ns);
                msg += " seq=" + std::to_string(stamped.value.stamp.frame_seq);
                msg += petit::common::LogRateLimiter::format_repeat_suffix(dec.repeat_count);
                on_log_(msg);
            }
        }
        return petit::Result<petit::StampedFrame>::failure(
            petit::ErrorCode::PerceptionStaleFrame,
            std::string("stale_frame:") + petit::frame_freshness_name(verdict.status));
    }
    return stamped;
}

petit::FrameStamp MaaFrameSource::query_controller_frame_stamp() const {
    if (!ctrl_ || !api_.ControllerGetInfo) return petit::FrameStamp::unknown();
    MaaStringBuffer* info_buf = api_.StringBufferCreate();
    if (!info_buf) return petit::FrameStamp::unknown();
    petit::FrameStamp stamp = petit::FrameStamp::unknown();
    if (api_.ControllerGetInfo(ctrl_, info_buf) && !api_.StringBufferIsEmpty(info_buf)) {
        std::string_view sv(
            api_.StringBufferGet(info_buf),
            static_cast<std::size_t>(api_.StringBufferSize(info_buf)));
        stamp = petit::parse_frame_stamp_json(sv);
    }
    api_.StringBufferDestroy(info_buf);
    return stamp;
}

double MaaOcrProvider::now_s() const noexcept {
    if (clock_fn_ != nullptr) {
        return clock_fn_(clock_ctx_);
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration<double>(now).count();
}

OcrProviderStats MaaOcrProvider::stats() const noexcept {
    OcrProviderStats s{};
    s.calls = stat_calls_.load(std::memory_order_relaxed);
    s.l1_hits = stat_l1_hits_.load(std::memory_order_relaxed);
    s.l2_hits = stat_l2_hits_.load(std::memory_order_relaxed);
    s.blank_skips = stat_blank_skips_.load(std::memory_order_relaxed);
    s.l3_calls = stat_l3_calls_.load(std::memory_order_relaxed);
    s.non_empty = stat_non_empty_.load(std::memory_order_relaxed);
    s.failures = stat_failures_.load(std::memory_order_relaxed);
    return s;
}

std::vector<petit::OcrHit> MaaOcrProvider::recognize(const petit::ImageView& frame, const petit::Rect& roi) {
    return recognize(frame, roi, petit::OcrOptions{});
}

std::vector<petit::OcrHit> MaaOcrProvider::recognize(const petit::ImageView& frame,
                                                     const petit::Rect& roi,
                                                     const petit::OcrOptions& options) {
    std::lock_guard<std::mutex> recognize_lock(recognize_mu_);
    std::vector<petit::OcrHit> out;
    if (!ctx_ || !tasker_ || frame.empty() || roi.empty()) return out;
    const petit::Rect region = roi.clamped(frame.width(), frame.height());
    if (region.empty()) return out;
    stat_calls_.fetch_add(1u, std::memory_order_relaxed);

    petit::OcrOptions eff_opts = options;
    if (eff_opts.only_rec && !petit::perception::is_ocr_only_rec_enabled_by_env()) {
        eff_opts.only_rec = false;
    }

    // 1. L1 同帧缓存短路：自动挂接当前线程绑定的 FramePerception，同帧同 ROI 且同识别模式零重复识别。
    auto* active_fp = petit::perception::onnx::ScopedFramePerception::current();
    const bool fp_matches =
        (active_fp != nullptr && petit::perception::onnx::ScopedFramePerception::matches_frame(frame));
    if (fp_matches) {
        if (const auto* cached = active_fp->try_hit_ocr_roi_cache(region, /*tolerance_px=*/0, eff_opts);
            cached != nullptr) {
            stat_l1_hits_.fetch_add(1u, std::memory_order_relaxed);
            if (!cached->empty()) {
                stat_non_empty_.fetch_add(1u, std::memory_order_relaxed);
            }
            return *cached;
        }
    }

    // 2. L2 跨帧 ROI 像素指纹短路：画面实质未变且未超 TTL 时 < 0.02ms 直接复用上次 OcrHit，
    //    彻底跳过 BGR24 拷贝与 PP-OCRv6 推理。
    const bool cross_cache_on = petit::perception::is_ocr_cross_frame_cache_enabled_by_env();
    petit::perception::OcrRoiFingerprint roi_fp{};
    double ts_s = 0.0;
    if (cross_cache_on || eff_opts.only_rec) {
        roi_fp = petit::perception::compute_ocr_roi_fingerprint(frame, region);
    }
    if (cross_cache_on) {
        ts_s = now_s();
        if (roi_fp.valid &&
            cross_frame_cache_.lookup(region, frame.width(), frame.height(), roi_fp, ts_s, out, eff_opts)) {
            stat_l2_hits_.fetch_add(1u, std::memory_order_relaxed);
            if (!out.empty()) {
                stat_non_empty_.fetch_add(1u, std::memory_order_relaxed);
            }
            if (fp_matches) {
                active_fp->record_external_ocr_roi_result(region, out, eff_opts);
            }
            return out;
        }
    }

    // 2.5 only_rec 空白 ROI 防幻觉短路：跳过 DBNet 后纯色/低对比度小框送入 CTC 易幻觉出随机短字符，
    //     复用已算出的 16x16 局部明暗跨度做零额外遍历过滤（阈值 18 灰度级远低于正常游戏字描边对比度）。
    static constexpr std::uint8_t kOnlyRecMinContrastSpan = 18u;
    if (eff_opts.only_rec && roi_fp.valid &&
        petit::perception::ocr_roi_fingerprint_max_span(roi_fp) < kOnlyRecMinContrastSpan) {
        stat_blank_skips_.fetch_add(1u, std::memory_order_relaxed);
        if (cross_cache_on) {
            cross_frame_cache_.store(region, frame.width(), frame.height(), roi_fp, out, ts_s, eff_opts);
        }
        if (fp_matches) {
            active_fp->record_external_ocr_roi_result(region, out, eff_opts);
        }
        return out;
    }

    // 3. L3 穿透调用 MaaFramework PP-OCRv6（严格仅记录静态 tag "ocr"，严禁携带识别文本防 PII 泄漏）。
    stat_l3_calls_.fetch_add(1u, std::memory_order_relaxed);
    PETIT_OP_SPAN(petit::common::OpCategory::Ocr, "ocr");
    const bool crop_to_roi =
        (region.x > 0 || region.y > 0 || region.w < frame.width() || region.h < frame.height());
    petit::Bgr24View bgr_guard;
    petit::Rect send_roi = region;
    if (crop_to_roi) {
        // 先在 C++ 侧裁出紧凑 BGR24 小图送入 MaaFramework，避免整帧传输与后端重复拷贝/转换。
        const petit::ImageView sub = frame.subview(region);
        if (sub.empty()) {
            stat_failures_.fetch_add(1u, std::memory_order_relaxed);
            return out;
        }
        bgr_guard = petit::Bgr24View(sub, /*require_contiguous=*/true);
        send_roi = {0, 0, region.w, region.h};
    } else {
        bgr_guard = petit::Bgr24View(frame, /*require_contiguous=*/true);
    }
    MaaImageBuffer* img_buf = make_cv8uc3_buffer(api_, bgr_guard.view());
    if (!img_buf) {
        stat_failures_.fetch_add(1u, std::memory_order_relaxed);
        return out;
    }

    petit::JsonValue roi_arr = petit::JsonValue::array();
    roi_arr.push_back(send_roi.x);
    roi_arr.push_back(send_roi.y);
    roi_arr.push_back(send_roi.w);
    roi_arr.push_back(send_roi.h);

    petit::JsonValue direct_param = petit::JsonValue::object();
    direct_param.set("roi", roi_arr);
    if (eff_opts.only_rec) {
        direct_param.set("only_rec", true);
    }
    if (!eff_opts.model.empty()) {
        direct_param.set("model", std::string(eff_opts.model));
    }

    MaaRecoId rid = api_.ContextRunRecognitionDirect(ctx_, "OCR", direct_param.dump().c_str(), img_buf);
    if (rid == MaaInvalidId) {
        petit::JsonValue node_cfg = petit::JsonValue::object();
        node_cfg.set("recognition", "OCR");
        node_cfg.set("roi", roi_arr);
        if (eff_opts.only_rec) {
            node_cfg.set("only_rec", true);
        }
        if (!eff_opts.model.empty()) {
            node_cfg.set("model", std::string(eff_opts.model));
        }
        petit::JsonValue override_root = petit::JsonValue::object();
        override_root.set("PetitOcrRegion", std::move(node_cfg));
        rid = api_.ContextRunRecognition(ctx_, "PetitOcrRegion", override_root.dump().c_str(), img_buf);
    }
    api_.ImageBufferDestroy(img_buf);

    // 调用失败或响应 JSON 损坏时严禁写入缓存，避免偶发错误在 TTL 窗口内被错误固化。
    if (rid == MaaInvalidId) {
        stat_failures_.fetch_add(1u, std::memory_order_relaxed);
        return out;
    }
    const std::string detail_json = fetch_reco_detail_json(api_, tasker_, rid);
    if (detail_json.empty()) {
        stat_failures_.fetch_add(1u, std::memory_order_relaxed);
        return out;
    }
    auto parsed = petit::parse_json(detail_json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        stat_failures_.fetch_add(1u, std::memory_order_relaxed);
        return out;
    }
    const auto* arr = parsed.value.find("filtered");
    bool from_all = false;
    if (!arr || !arr->is_array() || arr->as_array().empty()) {
        arr = parsed.value.find("all");
        from_all = true;
    }

    if (arr && arr->is_array()) {
        for (const auto& item : arr->as_array()) {
            if (!item.is_object()) continue;
            const auto* tv = item.find("text");
            if (!tv || !tv->is_string() || tv->as_string().empty()) continue;
            petit::OcrHit oh{};
            oh.text = tv->as_string();
            if (const auto* sv = item.find("score"); sv && sv->is_number()) {
                oh.score = sv->as_double(1.0);
            }
            if (const auto* bv = item.find("box"); bv && bv->is_array() && bv->as_array().size() >= 4) {
                const auto& b = bv->as_array();
                // 裁剪小图后 OCR 返回局部坐标，按实际钳位后的 region 偏移精准回算整帧坐标。
                oh.box = {b[0].as_int() + region.x, b[1].as_int() + region.y, b[2].as_int(), b[3].as_int()};
            }
            const bool compact_short_badge =
                (oh.text.size() <= 4u && oh.box.w >= 5 && oh.box.h >= 5 && oh.box.w <= 64 && oh.box.h <= 48);
            // only_rec 跳过 DBNet 后对 `all` 兜底项禁用 0.42 放宽，收紧至 0.65 防背景杂纹误读。
            const double min_all_score = eff_opts.only_rec ? 0.65 : (compact_short_badge ? 0.42 : 0.55);
            if (from_all && oh.score < min_all_score) continue;
            out.push_back(std::move(oh));
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const petit::OcrHit& a, const petit::OcrHit& b) { return a.score > b.score; });

    if (!out.empty()) {
        stat_non_empty_.fetch_add(1u, std::memory_order_relaxed);
    }

    // 有效识别结果（含合法空结果，用于挂机期无弹窗静默帧短路）统一回填 L2 与 L1 缓存。
    if (cross_cache_on && roi_fp.valid) {
        cross_frame_cache_.store(region, frame.width(), frame.height(), roi_fp, out, ts_s, eff_opts);
    }
    if (fp_matches) {
        active_fp->record_external_ocr_roi_result(region, out, eff_opts);
    }
    return out;
}

} // namespace petit::agent_rt
