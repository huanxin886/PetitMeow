#include <MaaAgentServer/MaaAgentServerAPI.h>
#include <MaaFramework/MaaAPI.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/bite_detector.hpp"
#include "petit/blueprint/task_blueprint_build.hpp"
#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/cooking_task.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/ort_fish_engine.hpp"
#include "petit/ort_session.hpp"
#include "petit/pond.hpp"
#include "petit/probe_runner.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/shop_craft.hpp"
#include "petit/task_album_sync.hpp"
#include "petit/tasks.hpp"
#include "petit/task_metric_stream.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/user_log.hpp"

namespace {

std::atomic<bool> g_signal_stop{false};

void handle_termination_signal(int /*sig*/) {
    // 信号处理器内仅写入原子标志，保持 async-signal-safe，由 watchdog 线程调用 ShutDown。
    g_signal_stop.store(true, std::memory_order_relaxed);
}

void log_stderr(std::string_view msg) {
    std::fprintf(stderr, "[petit-agent] %.*s\n", static_cast<int>(msg.size()), msg.data());
    std::fflush(stderr);
}

// 常规诊断输出走 stdout（RunLogKind.Agent，仅「全部」页签可见，避免满屏标红 AgentError）。
void log_diag(std::string_view msg) {
    std::fprintf(stdout, "[petit-agent] %.*s\n", static_cast<int>(msg.size()), msg.data());
    std::fflush(stdout);
}

// 面向用户的结构化进度日志走 stdout（@@PETIT:DEBUG|INFO|OK|WARN|ERR@@），进 App 默认「进度」页签并按主题分级上色。
void log_user(const char* level, std::string_view msg) {
    std::string clean;
    clean.reserve(msg.size());
    for (char c : msg) {
        if (c == '\r') continue;
        clean.push_back((c == '\n') ? ' ' : c);
    }
    if (clean.empty()) return;
    std::fprintf(stdout, "@@PETIT:%s@@ %s\n", level, clean.c_str());
    std::fflush(stdout);
}

void log_from_ctx(std::string_view msg) {
    // 采集请求、配置回执、风控硬熔断与指标行同属机器协议，原样输出，不要包成 @@PETIT:INFO@@ 污染结构化行
    if (msg.rfind("@@PETIT:METRIC@@ ", 0) == 0 ||
        msg.rfind("@@PETIT:SHOT@@ ", 0) == 0 ||
        msg.rfind("@@PETIT:CONFIG_ACK@@ ", 0) == 0 ||
        msg.rfind("@@PETIT:TASK_RESULT@@ ", 0) == 0 ||
        msg.rfind("@@PETIT:RISK@@ ", 0) == 0) {
        std::fwrite(msg.data(), 1, msg.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
        return;
    }
    const auto line = petit::classify_user_log(msg);
    log_user(line.level, line.text);
}

std::string format_fishing_summary_cn(const char* title, const petit::FixedFishingResult& r) {
    std::string s = std::string(title) + "结束（" +
                    (r.message.empty() ? std::string("已结束") : r.message) +
                    "）：抛竿 " + std::to_string(r.casts_attempted) +
                    "，上鱼 " + std::to_string(r.total_catches) +
                    "（新图鉴 " + std::to_string(r.new_catches) + "）" +
                    "，等咬超时 " + std::to_string(r.bite_timeouts) +
                    "，收线超时 " + std::to_string(r.reel_timeouts) +
                    "，断线脱钩 " + std::to_string(r.escaped) +
                    "，取消 " + std::to_string(r.cancelled_casts) +
                    "，红线 " + std::to_string(r.red_events) +
                    "，补食 " + std::to_string(r.eat_attempts);
    if (r.footprints_claimed > 0) s += "，顺手领足迹 " + std::to_string(r.footprints_claimed) + " 项";
    if (!r.summary.empty()) s += "｜" + r.summary;
    return s;
}

std::string format_patrol_summary_cn(const char* title, const petit::PatrolFishingResult& r) {
    std::string s = std::string(title) + "结束（" +
                    (r.message.empty() ? std::string("已结束") : r.message) +
                    "）：上鱼 " + std::to_string(r.total_catches) +
                    "（新图鉴 " + std::to_string(r.new_catches) + "）" +
                    "，发现鱼影 " + std::to_string(r.fish_sighted) +
                    "，抛竿 " + std::to_string(r.casts_attempted) +
                    "，等咬超时 " + std::to_string(r.bite_timeouts) +
                    "，收线超时 " + std::to_string(r.reel_timeouts) +
                    "，断线脱钩 " + std::to_string(r.escaped) +
                    "，掉头/换点 " + std::to_string(r.turnarounds) +
                    "，绕障 " + std::to_string(r.obstacle_bypasses) +
                    "，竞争避让 " + std::to_string(r.competitor_switches) +
                    "，红线 " + std::to_string(r.red_events) +
                    "，补食 " + std::to_string(r.eat_attempts);
    if (r.footprints_claimed > 0) s += "，顺手领足迹 " + std::to_string(r.footprints_claimed) + " 项";
    if (!r.summary.empty()) s += "｜" + r.summary;
    return s;
}

std::string format_claim_summary_cn(const char* title, const petit::ClaimTaskResult& r) {
    std::string s = std::string(title) + "：" +
                    (r.message.empty() ? std::string(r.ok ? "完成" : "失败") : r.message) +
                    "（巡检页签 " + std::to_string(r.tabs_visited) +
                    "，领取 " + std::to_string(r.claimed_count) +
                    "，关弹窗 " + std::to_string(r.popups_dismissed);
    if (r.skipped_forbidden > 0) {
        s += "，跳过消费/跳转项 " + std::to_string(r.skipped_forbidden);
    }
    s += "）";
    return s;
}

std::string get_env_str(const char* key, const char* fallback = "") {
    if (const char* v = std::getenv(key); v != nullptr) {
        return std::string(v);
    }
    return std::string(fallback);
}

std::string_view safe_sv(const char* s) {
    return s ? std::string_view(s) : std::string_view{};
}

class SystemClock final : public petit::IClock {
public:
    double now_s() const override {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return std::chrono::duration<double>(now).count();
    }

    void sleep_s(double seconds) override {
        if (seconds <= 0.0) return;
        // 分片睡眠以快速响应急停信号（最长 50ms 一检查）。
        double remaining = seconds;
        while (remaining > 0.0 && !g_signal_stop.load(std::memory_order_relaxed)) {
            const double slice = std::min(remaining, 0.05);
            std::this_thread::sleep_for(std::chrono::duration<double>(slice));
            remaining -= slice;
        }
    }
};

class MaaTouchBackend final : public petit::ITouchBackend {
public:
    explicit MaaTouchBackend(MaaController* ctrl) : ctrl_(ctrl) {}

    bool touch_down(int contact, int x, int y, int pressure) override {
        if (!ctrl_) return false;
        const MaaCtrlId id = MaaControllerPostTouchDown(ctrl_, contact, x, y, pressure);
        return id != MaaInvalidId && MaaControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    }

    bool touch_move(int contact, int x, int y, int pressure) override {
        if (!ctrl_) return false;
        const MaaCtrlId id = MaaControllerPostTouchMove(ctrl_, contact, x, y, pressure);
        return id != MaaInvalidId && MaaControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    }

    bool touch_up(int contact) override {
        if (!ctrl_) return false;
        const MaaCtrlId id = MaaControllerPostTouchUp(ctrl_, contact);
        return id != MaaInvalidId && MaaControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    }

    bool click(int x, int y, int contact, int pressure) override {
        if (!ctrl_) return false;
        // 不用 ClickV2：它内部的按住时长短到被游戏当成悬停，只出高亮不触发按钮（虚拟屏上尤其明显）。
        // 显式 down → 按住 kClickHoldMs → up，让触摸序列完整到足以被 UI 判为点击。
        constexpr int kClickHoldMs = 130;
        const MaaCtrlId down_id = MaaControllerPostTouchDown(ctrl_, contact, x, y, pressure);
        if (down_id == MaaInvalidId || MaaControllerWait(ctrl_, down_id) != MaaStatus_Succeeded) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kClickHoldMs));
        const MaaCtrlId up_id = MaaControllerPostTouchUp(ctrl_, contact);
        if (up_id == MaaInvalidId || MaaControllerWait(ctrl_, up_id) != MaaStatus_Succeeded) {
            // 抬指失败时同步补发并等待回执，避免异步悬挂导致卡指；本次点击仍按失败回报上层。
            const MaaCtrlId retry_up_id = MaaControllerPostTouchUp(ctrl_, contact);
            if (retry_up_id != MaaInvalidId) {
                (void)MaaControllerWait(ctrl_, retry_up_id);
            }
            return false;
        }
        return true;
    }

    bool swipe(int x1, int y1, int x2, int y2, int duration_ms, int contact, int pressure) override {
        if (!ctrl_) return false;
        const MaaCtrlId id = MaaControllerPostSwipeV2(ctrl_, x1, y1, x2, y2, duration_ms, contact, pressure);
        return id != MaaInvalidId && MaaControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    }

private:
    MaaController* ctrl_ = nullptr;
};

class MaaTextInputProvider final : public petit::IInputTextProvider {
public:
    explicit MaaTextInputProvider(MaaController* ctrl) : ctrl_(ctrl) {}

    bool input_text(std::string_view text) override {
        if (!ctrl_ || text.empty()) return false;
        const std::string owned(text);
        const MaaCtrlId id = MaaControllerPostInputText(ctrl_, owned.c_str());
        return id != MaaInvalidId && MaaControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    }

private:
    MaaController* ctrl_ = nullptr;
};

class MaaAppLauncher final : public petit::IAppLauncher {
public:
    explicit MaaAppLauncher(MaaController* ctrl) : ctrl_(ctrl) {}

    bool start_app(std::string_view package_or_intent) override {
        if (!ctrl_ || package_or_intent.empty()) return false;
        const std::string owned(package_or_intent);
        const MaaCtrlId id = MaaControllerPostStartApp(ctrl_, owned.c_str());
        return id != MaaInvalidId && MaaControllerWait(ctrl_, id) == MaaStatus_Succeeded;
    }

private:
    MaaController* ctrl_ = nullptr;
};

class MaaFrameSource final : public petit::IFrameSource {
public:
    explicit MaaFrameSource(MaaController* ctrl) : ctrl_(ctrl) {}

    void set_frame_observer(std::function<void(const petit::ImageView&)> cb) {
        on_frame_captured_ = std::move(cb);
    }

    petit::Result<petit::Image> capture() override {
        if (!ctrl_) return petit::Result<petit::Image>::failure("MaaController 为空");
        const MaaCtrlId cid = MaaControllerPostScreencap(ctrl_);
        if (cid == MaaInvalidId || MaaControllerWait(ctrl_, cid) != MaaStatus_Succeeded) {
            return petit::Result<petit::Image>::failure("MaaControllerPostScreencap 失败");
        }
        MaaImageBuffer* buf = MaaImageBufferCreate();
        if (!buf) return petit::Result<petit::Image>::failure("MaaImageBufferCreate 返回空");
        const MaaBool ok = MaaControllerCachedImage(ctrl_, buf);
        if (!ok || MaaImageBufferIsEmpty(buf)) {
            MaaImageBufferDestroy(buf);
            return petit::Result<petit::Image>::failure("MaaControllerCachedImage 为空");
        }
        const int32_t w = MaaImageBufferWidth(buf);
        const int32_t h = MaaImageBufferHeight(buf);
        const int32_t c = MaaImageBufferChannels(buf);
        const auto* raw = static_cast<const std::uint8_t*>(MaaImageBufferGetRawData(buf));
        if (!raw || w <= 0 || h <= 0 || (c != 1 && c != 3 && c != 4)) {
            MaaImageBufferDestroy(buf);
            return petit::Result<petit::Image>::failure("MaaImageBuffer 几何或通道数不受支持");
        }
        petit::Image img = petit::Image::from_raw(raw, w, h, c);
        MaaImageBufferDestroy(buf);
        if (on_frame_captured_) {
            auto cb = on_frame_captured_;
            cb(img.view());
        }
        return petit::Result<petit::Image>::success(std::move(img));
    }

private:
    MaaController* ctrl_ = nullptr;
    std::function<void(const petit::ImageView&)> on_frame_captured_;
};

std::string fetch_reco_detail_json(MaaTasker* tasker, MaaRecoId rid) {
    if (!tasker || rid == MaaInvalidId) return {};
    MaaStringBuffer* detail_buf = MaaStringBufferCreate();
    if (!detail_buf) return {};
    MaaBool hit = 0;
    const MaaBool got = MaaTaskerGetRecognitionDetail(
        tasker, rid, nullptr, nullptr, &hit, nullptr, detail_buf, nullptr, nullptr);
    std::string detail_json;
    if (got && !MaaStringBufferIsEmpty(detail_buf)) {
        detail_json.assign(MaaStringBufferGet(detail_buf),
                           static_cast<std::size_t>(MaaStringBufferSize(detail_buf)));
    }
    MaaStringBufferDestroy(detail_buf);
    return detail_json;
}

MaaImageBuffer* make_cv8uc3_buffer(const petit::ImageView& bgr) {
    if (bgr.empty() || bgr.channels() != 3 || bgr.stride() != bgr.width() * 3) return nullptr;
    MaaImageBuffer* img_buf = MaaImageBufferCreate();
    if (!img_buf) return nullptr;
    constexpr int32_t kCv8UC3 = 16;
    MaaImageBufferSetRawData(img_buf,
                             const_cast<std::uint8_t*>(bgr.data()),
                             bgr.width(),
                             bgr.height(),
                             kCv8UC3);
    return img_buf;
}

// 委派 MaaFramework 内置 PP-OCRv6。
class MaaOcrProvider final : public petit::IOcrProvider {
public:
    MaaOcrProvider(MaaContext* ctx, MaaTasker* tasker) : ctx_(ctx), tasker_(tasker) {}

    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        std::vector<petit::OcrHit> out;
        if (!ctx_ || !tasker_ || frame.empty() || roi.empty()) return out;
        // MaaFramework 把负坐标当「从右/下边缘倒数」：必须先钳到帧内，
        // 否则裁剪图上算出的负 x 会被反向定位到完全不相干的位置
        const petit::Rect region = roi.clamped(frame.width(), frame.height());
        if (region.empty()) return out;
        // 11d T01 步骤 1：紧凑 BGR24 帧零拷贝直传 MaaImageBufferSetRawData，避免同帧多次 OCR 重复整帧 memcpy。
        petit::Image bgr_owned;
        petit::ImageView bgr_view = frame;
        if (frame.channels() != 3 || frame.stride() != frame.width() * 3) {
            bgr_owned = petit::to_bgr24(frame);
            bgr_view = bgr_owned.view();
        }
        MaaImageBuffer* img_buf = make_cv8uc3_buffer(bgr_view);
        if (!img_buf) return out;

        petit::JsonValue roi_arr = petit::JsonValue::array();
        roi_arr.push_back(region.x);
        roi_arr.push_back(region.y);
        roi_arr.push_back(region.w);
        roi_arr.push_back(region.h);

        petit::JsonValue direct_param = petit::JsonValue::object();
        direct_param.set("roi", roi_arr);

        MaaRecoId rid = MaaContextRunRecognitionDirect(ctx_, "OCR", direct_param.dump().c_str(), img_buf);
        if (rid == MaaInvalidId) {
            petit::JsonValue node_cfg = petit::JsonValue::object();
            node_cfg.set("recognition", "OCR");
            node_cfg.set("roi", roi_arr);
            petit::JsonValue override_root = petit::JsonValue::object();
            override_root.set("PetitOcrRegion", std::move(node_cfg));
            rid = MaaContextRunRecognition(ctx_, "PetitOcrRegion", override_root.dump().c_str(), img_buf);
        }
        MaaImageBufferDestroy(img_buf);

        const std::string detail_json = fetch_reco_detail_json(tasker_, rid);
        if (detail_json.empty()) return out;
        auto parsed = petit::parse_json(detail_json);
        if (!parsed.ok() || !parsed.value.is_object()) return out;
        // MAA 的 filtered_results 已按 score 与重叠规则筛选过，best 只有一个；
        // all_results 是按引擎内部顺序（≈按 x）排列的未过滤列表，低分碎片会排在
        // 真实鱼名之前。历史日志里 "豪"(0.10) 抢走 "主刺盖鱼"(0.999) 即此故。
        const auto* arr = parsed.value.find("filtered");
        bool from_all = false;
        if (!arr || !arr->is_array() || arr->as_array().empty()) {
            arr = parsed.value.find("all");
            from_all = true;
        }
        if (!arr || !arr->is_array()) return out;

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
                oh.box = {b[0].as_int(), b[1].as_int(), b[2].as_int(), b[3].as_int()};
            }
            // 退回 all_results 时没有 MAA 的分数过滤，低分碎片（整块 ROI 被读成
            // 单字符时分数只有 0.08~0.26）会直接变成"渔获名"；但对尺寸紧凑的单字/短名牌（Issue #5）放宽至 0.42。
            const bool compact_short_badge =
                (oh.text.size() <= 4u && oh.box.w >= 5 && oh.box.h >= 5 && oh.box.w <= 64 && oh.box.h <= 48);
            if (from_all && oh.score < (compact_short_badge ? 0.42 : 0.55)) continue;
            out.push_back(std::move(oh));
        }
        // 即便退回 all_results，也按分数降序，让调用方的「取第一个」退化为「取最可信」。
        std::stable_sort(out.begin(), out.end(),
                         [](const petit::OcrHit& a, const petit::OcrHit& b) { return a.score > b.score; });
        return out;
    }

private:
    MaaContext* ctx_ = nullptr;
    MaaTasker* tasker_ = nullptr;
};

// 按需为 MaaFramework 内置推理（如 OCR）配置执行后端；默认 Auto(0) 零额外 RPC。
void apply_maa_inference_ep_once(MaaContext* ctx, MaaTasker* tasker, petit::InferenceEp ep) {
    MaaTasker* effective_tasker = tasker ? tasker : (ctx ? MaaContextGetTasker(ctx) : nullptr);
    MaaResource* res = effective_tasker ? MaaTaskerGetResource(effective_tasker) : nullptr;
    if (!res) {
        if (ep != petit::InferenceEp::Auto) {
            log_diag("提示: 无法获取 MaaResource，跳过 InferenceEp=" +
                     std::string(petit::inference_ep_to_string(ep)) + " 设置");
        }
        return;
    }
    const std::int32_t ep_val = petit::inference_ep_to_maa_value(ep);
    static std::mutex g_ep_mutex;
    static MaaResource* g_last_res = nullptr;
    static std::int32_t g_last_ep_val = 0;
    std::lock_guard<std::mutex> lk(g_ep_mutex);
    if (g_last_res == res && g_last_ep_val == ep_val) {
        return;
    }
    if (g_last_res != res && ep == petit::InferenceEp::Auto) {
        g_last_res = res;
        g_last_ep_val = ep_val;
        return;
    }
    MaaInferenceExecutionProvider opt_val = ep_val;
    const MaaBool ok = MaaResourceSetOption(
        res,
        MaaResOption_InferenceExecutionProvider,
        &opt_val,
        static_cast<MaaOptionValueSize>(sizeof(opt_val)));
    g_last_res = res;
    g_last_ep_val = ep_val;
    if (ok == 0) {
        log_diag("提示: MaaResourceSetOption(InferenceExecutionProvider=" +
                 std::string(petit::inference_ep_to_string(ep)) +
                 ", val=" + std::to_string(ep_val) +
                 ") 返回 false（资源可能已加载或当前构建不支持该 EP），保持现有后端");
    } else {
        log_diag("已应用 InferenceExecutionProvider=" +
                 std::string(petit::inference_ep_to_string(ep)) +
                 " (val=" + std::to_string(ep_val) + ")");
    }
}

struct AgentRuntime {
    petit::ResourceResolver resolver;
    petit::BackendCapability capability;
    petit::Insets safe_insets;
    int safe_insets_ref_short_side = 0;
    std::string display_mode;
    petit::InferenceEp inference_ep = petit::InferenceEp::Auto;
    petit::CoastalAiBundle coastal_ai;
    std::filesystem::path result_dir;

    void init_from_env() {
        std::error_code ec;
        const auto cwd = std::filesystem::current_path(ec);
        resolver = petit::ResourceResolver::from_environment(ec ? std::filesystem::path(".") : cwd);

        const auto result_dir_env = get_env_str("PETIT_RESULT_DIR", "");
        if (!result_dir_env.empty()) {
            result_dir = std::filesystem::path(result_dir_env);
        }

        const auto mode_str = get_env_str("PETIT_BACKEND_MODE", "shizuku");
        capability = petit::capability_for_backend(petit::parse_backend_mode(mode_str));
        display_mode = get_env_str("PETIT_DISPLAY_MODE", "virtual");
        inference_ep = petit::parse_inference_ep(get_env_str("PETIT_INFERENCE_EP", "auto"));

        const auto insets_str = get_env_str("PETIT_SAFE_INSETS", "0,0,0,0");
        auto parsed_insets = petit::CoordMapper::parse_safe_insets(insets_str);
        if (parsed_insets.ok()) {
            safe_insets = parsed_insets.value;
        } else {
            log_stderr("警告: " + parsed_insets.error + "，已回退 0,0,0,0");
            safe_insets = {};
        }
        safe_insets_ref_short_side = 0;
        const auto ref_short_str = get_env_str("PETIT_SAFE_INSETS_REF_SHORT_SIDE", "");
        if (!ref_short_str.empty()) {
            try {
                const int parsed_ref = std::stoi(ref_short_str);
                if (parsed_ref > 0) {
                    safe_insets_ref_short_side = parsed_ref;
                }
            } catch (...) {
                log_stderr("警告: PETIT_SAFE_INSETS_REF_SHORT_SIDE 非法: " + ref_short_str);
            }
        }

        const auto ort = petit::probe_onnxruntime_library("libonnxruntime.so");
        auto ai_load_opts = petit::CoastalAiLoadOptions::from_env();
        // 11e P1b：启动期按需懒加载赶海双检测器（7.8 MB），仅在进入赶海动作时加载，减少非赶海任务冷启动与常驻内存。
        ai_load_opts.load_beachcombing_detectors = false;
        std::vector<std::string> ai_warnings;
        (void)coastal_ai.load_from_resolver_with_options(resolver, ai_load_opts, &ai_warnings);
        for (const auto& warn : ai_warnings) {
            log_diag("AI模型回退提示: " + warn);
        }
        const auto& ort_rt = petit::OrtRuntime::instance();
        const auto& fish_det_status = coastal_ai.load_report().fish_det;
        const std::string fish_model_tag = fish_det_status.ready
            ? ("ready:" + fish_det_status.filename)
            : std::string("absent");

        const std::string res_bundle_tag = resolver.overlay_resource_roots().empty()
            ? std::string("720p_default")
            : ("overlay:" + resolver.overlay_resource_roots().back().filename().string());

        log_diag("启动参数 v0.2 backend=" + std::string(petit::backend_mode_to_string(capability.mode)) +
                 " display=" + display_mode +
                 " res=" + res_bundle_tag +
                 " insets=" + insets_str +
                 " insets_ref_short=" + std::to_string(safe_insets_ref_short_side) +
                 " ep=" + std::string(petit::inference_ep_to_string(inference_ep)) +
                 " fish_onnx=" + fish_model_tag +
                 " ort=" + (ort.loaded ? (ort.version_string + "/api" + std::to_string(ort.negotiated_api_version))
                                        : ("degraded:" + ort.error)));
        log_diag("CoastalAiBundle 加载: ort=" +
                 (ort_rt.available()
                      ? (ort_rt.version_string() + "/api" + std::to_string(ort_rt.api_version()))
                      : ("degraded:" + ort_rt.last_error())) +
                 " " + coastal_ai.load_report().format_diag_summary());
    }
};

struct ActionSession {
    MaaTasker* tasker = nullptr;
    MaaController* ctrl = nullptr;
    SystemClock clock;
    MaaTouchBackend touch_backend;
    petit::TouchGuard touch_guard;
    MaaTextInputProvider text_input;
    MaaAppLauncher app_launcher;
    MaaFrameSource frame_source;
    MaaOcrProvider ocr;
    petit::CoordMapper mapper;
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    petit::TemplateHudProbe hud_probe;
    petit::VisionBundle vision;
    petit::ViewportGeometrySettler viewport_settler;
    const AgentRuntime* runtime_ref = nullptr;
    petit::TaskContext task_ctx;

    ActionSession(MaaContext* ctx, const AgentRuntime& rt, bool load_v2_vision)
        : tasker(MaaContextGetTasker(ctx)),
          ctrl(tasker ? MaaTaskerGetController(tasker) : nullptr),
          touch_backend(ctrl),
          touch_guard(touch_backend, rt.capability),
          text_input(ctrl),
          app_launcher(ctrl),
          frame_source(ctrl),
          ocr(ctx, tasker),
          mapper(1280, 720, rt.safe_insets),
          runtime_ref(&rt) {
        apply_maa_inference_ep_once(ctx, tasker, rt.inference_ep);
        viewport_settler.base_safe_insets = rt.safe_insets;
        viewport_settler.ref_short_side = rt.safe_insets_ref_short_side;
        auto first = frame_source.capture();
        if (first.ok()) {
            (void)viewport_settler.observe_frame(first.value.view(), mapper);
        } else if (ctrl) {
            int32_t rw = 0, rh = 0;
            if (MaaControllerGetResolution(ctrl, &rw, &rh) && rw > 0 && rh > 0) {
                const auto scaled_insets = petit::CoordMapper::scale_safe_insets(
                    rt.safe_insets, rw, rh, rt.safe_insets_ref_short_side);
                mapper.update_frame_geometry(rw, rh, scaled_insets);
            }
        }
        if (auto pr = mapper.load_profiles(rt.resolver); !pr.ok()) {
            log_stderr("警告: 加载校准 profile 失败: " + pr.error);
        }
        {
            const auto eff = mapper.safe_insets();
            const auto sr = mapper.safe_rect();
            const auto ep = mapper.bottom_anchored_point("eat_button");
            log_diag("视口映射: frame=" + std::to_string(mapper.frame_width()) + "x" +
                     std::to_string(mapper.frame_height()) +
                     " eff_insets=" + std::to_string(eff.left) + "," + std::to_string(eff.top) + "," +
                     std::to_string(eff.right) + "," + std::to_string(eff.bottom) +
                     " settled=" + std::to_string(viewport_settler.settled ? 1 : 0) +
                     " safe_rect=" + std::to_string(sr.x) + "," + std::to_string(sr.y) + "," +
                     std::to_string(sr.w) + "x" + std::to_string(sr.h) +
                     " eat_button=(" + std::to_string(ep.x) + "," + std::to_string(ep.y) + ")");
        }
        (void)bite.load_from_resolver(rt.resolver, mapper.scale());
        if (!viewport_settler.settled) {
            // 首帧为空或纯黑启动幕（如虚拟屏 blankIfVacant）时，等首张可见有效帧到达后一次性刷新黑边与模板尺度。
            frame_source.set_frame_observer([this](const petit::ImageView& fv) {
                if (viewport_settler.settled || runtime_ref == nullptr) return;
                bool size_changed = false;
                bool scale_changed = false;
                const bool changed = viewport_settler.observe_frame(fv, mapper, &size_changed, &scale_changed);
                if (changed) {
                    if (size_changed) {
                        if (auto pr = mapper.load_profiles(runtime_ref->resolver); !pr.ok()) {
                            log_stderr("警告: 延迟刷新校准 profile 失败: " + pr.error);
                        }
                    }
                    if (scale_changed || size_changed) {
                        (void)bite.load_from_resolver(runtime_ref->resolver, mapper.scale());
                    }
                    const auto eff = mapper.safe_insets();
                    const auto sr = mapper.safe_rect();
                    log_diag("视口延迟稳定刷新: frame=" + std::to_string(mapper.frame_width()) + "x" +
                             std::to_string(mapper.frame_height()) +
                             " eff_insets=" + std::to_string(eff.left) + "," + std::to_string(eff.top) + "," +
                             std::to_string(eff.right) + "," + std::to_string(eff.bottom) +
                             " safe_rect=" + std::to_string(sr.x) + "," + std::to_string(sr.y) + "," +
                             std::to_string(sr.w) + "x" + std::to_string(sr.h));
                }
                if (viewport_settler.settled) {
                    frame_source.set_frame_observer({});
                }
            });
        }
        (void)food.load_from_resolver(rt.resolver);
        (void)dialogue.load_from_resolver(rt.resolver);
        (void)hud_probe.load_from_resolver(rt.resolver);
        if (load_v2_vision) {
            std::vector<std::string> warns;
            vision.load_from_resolver(rt.resolver, &warns);
            for (const auto& w : warns) {
                log_diag("提示(模板可选): " + w);
            }
        }
        vision.bobber.set_reticle_classifier(&rt.coastal_ai.reticle);

        task_ctx.frames = &frame_source;
        task_ctx.touch = &touch_guard;
        task_ctx.ocr = &ocr;
        task_ctx.clock = &clock;
        task_ctx.mapper = &mapper;
        task_ctx.bite = &bite;
        task_ctx.food = &food;
        task_ctx.dialogue = &dialogue;
        task_ctx.hud_probe = hud_probe.has_rod_template() ? &hud_probe : nullptr;
        task_ctx.text_input = &text_input;
        task_ctx.app_launcher = &app_launcher;
        task_ctx.resolver = &rt.resolver;
        task_ctx.vision = &vision;
        task_ctx.coastal_ai = &rt.coastal_ai;
        task_ctx.request_task_stop = [this]() {
            if (tasker != nullptr) {
                (void)MaaTaskerPostStop(tasker);
            }
        };
        task_ctx.is_stopping = [this]() {
            return g_signal_stop.load(std::memory_order_relaxed) ||
                   (tasker != nullptr && MaaTaskerStopping(tasker) != 0);
        };
        task_ctx.log = log_from_ctx;
        if (!rt.result_dir.empty()) {
            std::string active_exec_id;
            if (const auto owner = petit::read_active_task_context(rt.result_dir); owner.has_value()) {
                active_exec_id = owner->execution_id;
                petit::bind_task_metrics(task_ctx, *owner);
            }
            const auto result_dir = rt.result_dir;
            task_ctx.stop_attribution = [result_dir, active_exec_id]() {
                return petit::read_stop_signal(result_dir, active_exec_id);
            };
        }
    }
};

// 通用非巡逻 Action 的 v2 兼容配置回执：对齐 Kotlin 18 排除键与递归升序规范化，
// 当 `_petit_stamp.semanticHash` 失配时输出 accepted=false 并返回 false 直接阻断首触。
bool emit_generic_config_ack_v2_if_present(const petit::TaskContext& ctx,
                                           std::string_view action_name,
                                           std::string_view param_sv) {
    return petit::coastal::emit_generic_config_ack_v2_if_present(ctx, action_name, param_sv);
}

std::mutex g_account_uid_mu;
std::string g_recognized_account_exec_key;

// 在主世界就绪或动作入口尝试做一次右下角 UID OCR 并输出加盐哈希（不落盘/不输出明文 UID，单次 execution 内识别成功后去重）
void maybe_detect_and_emit_account_uid(petit::TaskContext& ctx,
                                       const AgentRuntime& rt) {
    try {
        if (const char* multi = std::getenv("PETIT_MULTI_ACCOUNT_STATS")) {
            const std::string_view v(multi);
            if (v == "0" || v == "false" || v == "FALSE") return;
        }
        if (!ctx.frames || !ctx.ocr || !ctx.mapper || ctx.should_stop()) return;

        std::string exec_key = "default";
        if (const auto active = petit::read_active_task_context(rt.result_dir);
            active.has_value() && !active->execution_id.empty()) {
            exec_key = active->execution_id;
        }
        {
            std::lock_guard<std::mutex> lock(g_account_uid_mu);
            if (g_recognized_account_exec_key == exec_key) return;
        }

        std::filesystem::path salt_path;
        if (const char* env_salt = std::getenv("PETIT_ACCOUNT_SALT_FILE");
            env_salt && env_salt[0] != '\0') {
            salt_path = std::filesystem::path(env_salt);
        } else if (const char* user_dir = std::getenv("PI_USER_DATA_DIR");
                   user_dir && user_dir[0] != '\0') {
            salt_path = std::filesystem::path(user_dir) / "account_salt.bin";
        } else {
            return;
        }

        const std::string salt = petit::AccountUidReader::load_or_create_local_salt(salt_path);
        if (salt.empty()) return;

        const auto frame_res = ctx.frames->capture();
        if (!frame_res.ok() || frame_res.value.empty()) return;

        const auto det = petit::AccountUidReader::detect_account_hash(ctx, frame_res.value.view(), salt);
        petit::AccountUidReader::emit_account_metric(ctx, det);
        if (det.recognized) {
            std::lock_guard<std::mutex> lock(g_account_uid_mu);
            g_recognized_account_exec_key = exec_key;
        }
    } catch (...) {
        // 账号归属识别为非关键附加能力，任何异常不得影响主任务执行
    }
}

template <typename Fn>
MaaBool run_guarded(MaaContext* context,
                    const char* custom_action_param,
                    void* trans_arg,
                    const char* name,
                    bool load_v2_vision,
                    Fn&& fn,
                    bool emit_generic_ack = true) {
    const auto* rt = static_cast<const AgentRuntime*>(trans_arg);
    if (!context || !rt) return 0;
    try {
        ActionSession session(context, *rt, load_v2_vision);
        if (!session.ctrl) {
            log_stderr(std::string(name) + ": 无法获取 MaaController");
            return 0;
        }
        const std::string_view param_sv = safe_sv(custom_action_param);
        if (emit_generic_ack &&
            !emit_generic_config_ack_v2_if_present(session.task_ctx, name, param_sv)) {
            return 0;
        }
        maybe_detect_and_emit_account_uid(session.task_ctx, *rt);
        return fn(session.task_ctx, param_sv) ? 1 : 0;
    } catch (const std::exception& e) {
        log_stderr(std::string(name) + " 异常: " + e.what());
        return 0;
    } catch (...) {
        log_stderr(std::string(name) + " 未知异常");
        return 0;
    }
}

#define DEFINE_ACTION(fn_name, action_label, need_v2, body)                                            \
    MaaBool MAA_CALL fn_name(MaaContext* context, MaaTaskId, const char*, const char*,                 \
                             const char* param, MaaRecoId, const MaaRect*, void* trans_arg) {          \
        return run_guarded(context, param, trans_arg, action_label, need_v2,                           \
                           [](petit::TaskContext& ctx, std::string_view p) -> bool { body });          \
    }

void emit_structured_task_result(const AgentRuntime& rt,
                                 const petit::StartGameResult& r,
                                 std::string_view action_name) {
    const auto active = petit::read_active_task_context(rt.result_dir);
    if (!active.has_value()) return;
    const std::string json_payload = petit::format_start_game_result_json(r, *active, action_name);
    (void)petit::write_task_result_atomic(rt.result_dir, *active, json_payload);
    // 兜底输出：磁盘不可写时 Runner 直接泵线程可截获该结构化行（绝不经 DROP_OLDEST 流）。
    std::fprintf(stdout, "@@PETIT:TASK_RESULT@@ %s\n", json_payload.c_str());
    std::fflush(stdout);
}

MaaBool MAA_CALL act_start_game(MaaContext* context, MaaTaskId, const char*, const char*,
                                const char* param, MaaRecoId, const MaaRect*, void* trans_arg) {
    const auto* rt = static_cast<const AgentRuntime*>(trans_arg);
    if (!context || !rt) return 0;
    try {
        ActionSession session(context, *rt, true);
        if (!session.ctrl) {
            petit::StartGameResult fail{};
            fail.success = false;
            fail.world_ready = false;
            fail.last_stage = petit::StartGameStage::CaptureFailed;
            fail.last_observed_stage = petit::StartGameStage::CaptureFailed;
            fail.error_code = "CAPTURE_FAILED";
            fail.message = "PetitStartGame: 无法获取 MaaController";
            emit_structured_task_result(*rt, fail, "PetitStartGame");
            log_stderr(fail.message);
            return 0;
        }
        const std::string_view param_sv = safe_sv(param);
        (void)petit::coastal::emit_pi_config_ack_if_present(session.task_ctx, "PetitStartGame", param_sv);
        const auto cfg = petit::StartGameConfig::from_json(param_sv);
        const auto r = petit::run_start_game(session.task_ctx, cfg);
        if (r.world_ready) {
            maybe_detect_and_emit_account_uid(session.task_ctx, *rt);
        }
        emit_structured_task_result(*rt, r, "PetitStartGame");
        if (!cfg.probe_only) {
            const std::string line = "启动进游" + std::string(r.success ? "成功" : "未完成") +
                                     "（耗时 " + std::to_string(static_cast<int>(r.elapsed_s)) + "s，点击开始 " +
                                     std::to_string(r.start_clicks) + " / 进入 " + std::to_string(r.enter_clicks) +
                                     " / 关弹窗 " + std::to_string(r.popups_dismissed) + "）：" + r.message;
            const bool is_user_stop = (r.error_code == "TASK_CANCELLED");
            log_user(r.success ? "OK" : (is_user_stop ? "WARN" : "ERR"), line);
        } else if (!r.success && !session.task_ctx.should_stop()) {
            const std::string line = "主世界就绪检查未通过（耗时 " +
                                     std::to_string(static_cast<int>(r.elapsed_s)) + "s）：" + r.message +
                                     "；请先切回游戏主世界，或在任务队列中勾选「启动游戏」";
            log_user("WARN", line);
        }
        return r.success ? 1 : 0;
    } catch (const std::exception& e) {
        petit::StartGameResult fail{};
        fail.success = false;
        fail.world_ready = false;
        fail.last_stage = petit::StartGameStage::CaptureFailed;
        fail.last_observed_stage = petit::StartGameStage::CaptureFailed;
        fail.error_code = "AGENT_EXCEPTION";
        fail.message = std::string("PetitStartGame 异常: ") + e.what();
        emit_structured_task_result(*rt, fail, "PetitStartGame");
        log_stderr(fail.message);
        return 0;
    } catch (...) {
        petit::StartGameResult fail{};
        fail.success = false;
        fail.world_ready = false;
        fail.last_stage = petit::StartGameStage::CaptureFailed;
        fail.last_observed_stage = petit::StartGameStage::CaptureFailed;
        fail.error_code = "AGENT_EXCEPTION";
        fail.message = "PetitStartGame 未知异常";
        emit_structured_task_result(*rt, fail, "PetitStartGame");
        log_stderr(fail.message);
        return 0;
    }
}
DEFINE_ACTION(act_claim_mail, "PetitClaimMail", true, {
    const auto r = petit::run_claim_mail(ctx, petit::ClaimMailConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("飞件箱", r));
    return r.ok;
})
DEFINE_ACTION(act_claim_events, "PetitClaimEvents", true, {
    const auto r = petit::run_claim_events(ctx, petit::ClaimEventsConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("活动中心", r));
    return r.ok;
})
DEFINE_ACTION(act_claim_footprints, "PetitClaimFootprints", true, {
    const auto r = petit::run_claim_footprints(ctx, petit::ClaimFootprintsConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("络米足迹", r));
    return r.ok;
})
DEFINE_ACTION(act_claim_encyclopedia, "PetitClaimEncyclopedia", true, {
    const auto r = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("万象收藏", r));
    return r.ok;
})
DEFINE_ACTION(act_album_sync, "PetitAlbumSync", true, {
    const auto r = petit::run_album_sync(ctx, petit::AlbumSyncConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_claim_bazaar_daily, "PetitClaimBazaarDaily", true, {
    const auto r = petit::run_claim_bazaar_daily(ctx, petit::ClaimBazaarDailyConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_claim_summary_cn("街市每日交游", r));
    return r.ok;
})
DEFINE_ACTION(act_redeem_codes, "PetitRedeemCodes", true, {
    const auto r = petit::run_redeem_codes(ctx, petit::RedeemCodesConfig::from_json(p));
    const char* lvl = r.ok ? (r.retryable_errors > 0 ? "WARN" : "OK") : (ctx.should_stop() ? "WARN" : "ERR");
    log_user(lvl, r.message);
    return r.ok;
})
DEFINE_ACTION(act_npc_chat, "PetitNpcChat", true, {
    const auto r = petit::run_npc_chat(ctx, petit::NpcChatConfig::from_json(p));
    const std::string line = "友邻聊天：" + r.message + "（完成 " + std::to_string(r.rounds_completed) +
                             " 轮，取消输入弹窗 " + std::to_string(r.text_modals_cancelled) +
                             " 次，信标寻路 " + std::to_string(r.nav_attempts) + " 次）";
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_fixed_fishing, "PetitFixedFishing", true, {
    const auto r = petit::run_fixed_fishing(ctx, petit::FixedFishingConfig::from_json(p));
    const bool stopped = (r.reason == petit::FishingStopReason::Stopped);
    const bool failed = (r.reason == petit::FishingStopReason::CaptureFailed ||
                         r.reason == petit::FishingStopReason::InvalidCustomStop ||
                         r.reason == petit::FishingStopReason::NetworkFatal);
    log_user(failed ? "ERR" : (stopped ? "WARN" : "OK"), format_fishing_summary_cn("定点钓鱼", r));
    return !failed && !ctx.should_stop();
})
MaaBool MAA_CALL act_coastal_fishing(MaaContext* context,
                                     MaaTaskId,
                                     const char*,
                                     const char*,
                                     const char* param,
                                     MaaRecoId,
                                     const MaaRect*,
                                     void* trans_arg) {
    const auto* rt = static_cast<const AgentRuntime*>(trans_arg);
    return run_guarded(
        context, param, trans_arg, "PetitCoastalFishing", true,
        [rt](petit::TaskContext& ctx, std::string_view p) -> bool {
            petit::PatrolConfigRuntimeMeta meta{};
            meta.coastal_seg_ready = (rt != nullptr && rt->coastal_ai.segmenter.ready());
            meta.contour_offset_px_720 = 50;
            meta.touch_backend =
                (rt != nullptr) ? petit::backend_mode_to_string(rt->capability.mode) : std::string("unknown");
            const auto r = petit::run_coastal_fishing_from_json(ctx, p, 165.0, "PetitCoastalFishing", &meta);
            log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_patrol_summary_cn("海岸巡海钓鱼", r));
            return r.ok;
        },
        /*emit_generic_ack=*/false);
}
DEFINE_ACTION(act_river_fishing, "PetitRiverFishing", true, {
    const auto r = petit::run_river_fishing(ctx, petit::PatrolFishingConfig::from_json(p, 120.0));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_patrol_summary_cn("河流巡逻钓鱼", r));
    return r.ok;
})
DEFINE_ACTION(act_pond_fishing, "PetitInlandLakeFishing", true, {
    const auto r = petit::run_pond_fishing(ctx, petit::PondFishingConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_patrol_summary_cn("沿线鱼塘钓鱼", r));
    return r.ok && !ctx.should_stop();
})
DEFINE_ACTION(act_bazaar_bridge_fishing, "PetitBazaarBridgeFishing", true, {
    const auto r = petit::run_bazaar_bridge_fishing(ctx, petit::PatrolFishingConfig::from_json(p, 140.0));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), format_patrol_summary_cn("街市绕桥钓鱼", r));
    return r.ok;
})
DEFINE_ACTION(act_coastal_pickup, "PetitCoastalPickup", true, {
    const auto r = petit::run_coastal_pickup(ctx, petit::CoastalPickupConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_exploration_assist, "PetitExplorationAssist", true, {
    const auto r = petit::run_exploration_assist(ctx, petit::ExplorationAssistConfig::from_json(p));
    const std::string line = "探索辅助（" + r.message + "）：拾取 " + std::to_string(r.pickups) +
                             "（拒收 " + std::to_string(r.pickups_rejected) + "），跳跃 " +
                             std::to_string(r.jumps) + "，钳子 " + std::to_string(r.tongs_caught) +
                             "，捕虫 " + std::to_string(r.bugs_caught) + "，收鱼 " +
                             std::to_string(r.fish_caught) + "，对话 " + std::to_string(r.dialogue_actions) +
                             "，补食 " + std::to_string(r.eat_actions) + "，烹饪 " +
                             std::to_string(r.cook_actions) + "，演奏 " + std::to_string(r.rhythm_songs) +
                             "，足迹 " + std::to_string(r.footprints_claimed) + "，收藏 " +
                             std::to_string(r.encyclopedia_claimed);
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_cooking, "PetitAutoCooking", true, {
    const auto r = petit::run_auto_cook_task(ctx, petit::AutoCookTaskConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_assist_crafting, "PetitAssistCrafting", true, {
    const auto r = petit::run_assist_crafting(ctx, petit::AssistCraftingConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_shop_bulk_buy, "PetitShopBulkBuy", true, {
    const auto r = petit::run_shop_bulk_buy(ctx, petit::ShopBulkBuyConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_auto_pickup, "PetitAutoPickup", true, {
    const auto r = petit::run_auto_pickup(ctx, petit::AutoPickupConfig::from_json(p));
    const std::string line = "自动拾取（" + r.message + "）：拾取 " + std::to_string(r.pickups) +
                             "，拒收/拦截 " + std::to_string(r.pickups_rejected);
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_bug_catch, "PetitAutoBugCatch", true, {
    const auto r = petit::run_auto_bug_catch(ctx, petit::YellowCatchTaskConfig::from_json(p));
    const std::string line = "自动捕虫（" + r.message + "）：捕获 " + std::to_string(r.bugs_caught) +
                             "，补食 " + std::to_string(r.eat_actions);
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_tongs, "PetitAutoTongs", true, {
    const auto r = petit::run_auto_tongs(ctx, petit::YellowCatchTaskConfig::from_json(p));
    const std::string line = "自动赶海钳（" + r.message + "）：捕获 " + std::to_string(r.tongs_caught) +
                             "，补食 " + std::to_string(r.eat_actions);
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_auto_rhythm, "PetitAutoRhythm", true, {
    const auto r = petit::run_auto_rhythm(ctx, petit::AutoRhythmConfig::from_json(p));
    log_user(r.ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), r.message);
    return r.ok;
})
DEFINE_ACTION(act_auto_reel, "PetitAutoReel", false, {
    const auto r = petit::run_auto_reel(ctx, petit::AutoReelConfig::from_json(p));
    const bool stopped = (r.reason == petit::FishingStopReason::Stopped);
    const bool failed = (r.reason == petit::FishingStopReason::CaptureFailed ||
                         r.reason == petit::FishingStopReason::NetworkFatal);
    log_user(failed ? "ERR" : (stopped ? "WARN" : "OK"), format_fishing_summary_cn("自动提竿收线", r));
    return !failed && !ctx.should_stop();
})
DEFINE_ACTION(act_auto_eat, "PetitAutoEat", false, {
    const auto r = petit::run_auto_eat(ctx, petit::AutoEatConfig::from_json(p), false);
    const bool ok = (r.outcome != petit::EatOutcome::CaptureFailed && !ctx.should_stop());
    const std::string line = "自动补食：尝试 " + std::to_string(r.attempts) + " 次，过饱取消 " +
                             std::string(r.overeat_cancelled ? "是" : "否") + "，" + r.message;
    log_user(ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return ok;
})
DEFINE_ACTION(act_auto_dialogue, "PetitAutoDialogue", false, {
    const auto r = petit::run_auto_dialogue(ctx, petit::AutoDialogueConfig::from_json(p));
    const bool ok = (r.reason != petit::DialogueStopReason::CaptureFailed && !ctx.should_stop());
    const std::string line = "自动对话：点击 " + std::to_string(r.taps) + " 次，等待省略号 " +
                             std::to_string(r.waiting_dots_polls) + " 次，" + r.message;
    log_user(ok ? "OK" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return ok;
})
DEFINE_ACTION(act_auto_navigate, "PetitAutoNavigate", true, {
    const auto r = petit::run_auto_navigate(ctx, petit::AutoNavigateConfig::from_json(p));
    const std::string line = "信标寻路：" + r.message + "（耗时 " +
                             std::to_string(static_cast<int>(r.elapsed_s)) + "s，命中信标 " +
                             std::to_string(r.beacon_hits) + "，跳跃 " + std::to_string(r.jumps) +
                             "，绕行 " + std::to_string(r.flank_unsticks) + "，反转俯仰 " +
                             std::to_string(r.pitch_inversions) + "）";
    log_user((r.ok && r.arrived) ? "OK" : (ctx.should_stop() ? "WARN" : (r.ok ? "WARN" : "ERR")), line);
    return r.ok;
})
DEFINE_ACTION(act_inspect_ui, "PetitInspectUI", false, {
    const auto r = petit::run_inspect_ui(ctx, petit::InspectUiConfig::from_json(p));
    log_user(r.ok ? "OK" : "ERR", "界面诊断（OCR " + std::to_string(r.ocr_hits_total) + " 条）：" + r.message);
    return r.ok;
})
DEFINE_ACTION(act_island_map_init, "PetitIslandMapInit", true, {
    return petit::run_island_map_init(ctx, petit::nav::IslandMapInitConfig::from_json(p));
})
DEFINE_ACTION(act_island_map_update, "PetitIslandMapUpdate", true, {
    return petit::run_island_map_update(ctx, petit::nav::IslandMapUpdateConfig::from_json(p));
})
DEFINE_ACTION(act_auto_woodcutting, "PetitAutoWoodcutting", true, {
    return petit::run_auto_woodcutting(ctx, petit::nav::AutoWoodcuttingConfig::from_json(p));
})
DEFINE_ACTION(act_coastal_micro_step, "PetitCoastalMicroStep", true, {
    const auto r = petit::coastal::run_coastal_micro_slice(
        ctx, petit::coastal::CoastalMicroConfig::from_json(p));
    const std::string line = std::string("海岸短周期步进 [") +
                             petit::coastal::coastal_micro_outcome_to_string(r.outcome) + "]：" +
                             r.message + "（ticks=" + std::to_string(r.ticks_executed) +
                             "，钳子=" + std::to_string(r.tongs_caught) +
                             "，抛竿=" + std::to_string(r.casts_released) +
                             "，绕障=" + std::to_string(r.obstacle_bypasses) +
                             "，掉头=" + std::to_string(r.turnarounds) + "）";
    log_user(r.ok ? "INFO" : (ctx.should_stop() ? "WARN" : "ERR"), line);
    return r.ok;
})
DEFINE_ACTION(act_planet_blueprint_build, "PetitPlanetBlueprintBuild", false, {
    // DEFINE_ACTION 已通过 run_guarded 自动执行 S1 通用配置回执（emit_generic_config_ack_v2_if_present），
    // 此处仅执行严格只读蓝图加载、BPP 快照差分预演与 B1/B3 实机标定门禁拦截（零盲点落指）。
    const auto cfg = petit::blueprint::BlueprintBuildConfig::from_json(p);
    petit::blueprint::BlueprintBuildContext bp_ctx{};
    if (ctx.resolver != nullptr) {
        bp_ctx.overrides_dir = ctx.resolver->overrides_root();
    }
    bp_ctx.is_stopping = ctx.is_stopping;
    bp_ctx.log = ctx.log;
    const auto r = petit::blueprint::run_planet_blueprint_build(bp_ctx, cfg);
    const char* lvl = r.ok ? "OK" : ((ctx.should_stop() || r.calibration_gate_blocked) ? "WARN" : "ERR");
    log_user(lvl, petit::blueprint::format_blueprint_build_summary_cn(r));
    return r.ok;
})

#undef DEFINE_ACTION

} // namespace

int main(int argc, char** argv) {
    // 离线视觉探针模式：必须在 MaaAgentServerStartUp 之前分支返回，绝不阻塞在 RPC socket。
    if (argc >= 2 && argv[1] != nullptr && std::string_view(argv[1]) == "--probe") {
        return petit::run_probe_cli(argc, argv);
    }
    if (argc < 2 || argv[argc - 1] == nullptr || argv[argc - 1][0] == '\0') {
        std::fprintf(stderr, "usage: %s [args...] <socket_identifier>\n",
                     argc > 0 ? argv[0] : "libpetit_agent.so");
        return 2;
    }
    const char* identifier = argv[argc - 1];

    std::signal(SIGINT, handle_termination_signal);
    std::signal(SIGTERM, handle_termination_signal);

    AgentRuntime runtime;
    runtime.init_from_env();

    struct ActionReg { const char* name; MaaCustomActionCallback cb; };
    // 注册全量 33 个自定义 Action（含图鉴进度同步 PetitAlbumSync）。
    const ActionReg kActions[] = {
        {"PetitStartGame", act_start_game},
        {"PetitClaimMail", act_claim_mail},
        {"PetitClaimEvents", act_claim_events},
        {"PetitClaimFootprints", act_claim_footprints},
        {"PetitClaimEncyclopedia", act_claim_encyclopedia},
        {"PetitAlbumSync", act_album_sync},
        {"PetitClaimBazaarDaily", act_claim_bazaar_daily},
        {"PetitRedeemCodes", act_redeem_codes},
        {"PetitNpcChat", act_npc_chat},
        {"PetitFixedFishing", act_fixed_fishing},
        {"PetitCoastalFishing", act_coastal_fishing},
        {"PetitRiverFishing", act_river_fishing},
        {"PetitInlandLakeFishing", act_pond_fishing},
        {"PetitBazaarBridgeFishing", act_bazaar_bridge_fishing},
        {"PetitCoastalPickup", act_coastal_pickup},
        {"PetitExplorationAssist", act_exploration_assist},
        {"PetitAutoCooking", act_auto_cooking},
        {"PetitAssistCrafting", act_assist_crafting},
        {"PetitShopBulkBuy", act_shop_bulk_buy},
        {"PetitAutoPickup", act_auto_pickup},
        {"PetitAutoBugCatch", act_auto_bug_catch},
        {"PetitAutoTongs", act_auto_tongs},
        {"PetitAutoRhythm", act_auto_rhythm},
        {"PetitAutoReel", act_auto_reel},
        {"PetitAutoEat", act_auto_eat},
        {"PetitAutoDialogue", act_auto_dialogue},
        {"PetitAutoNavigate", act_auto_navigate},
        {"PetitInspectUI", act_inspect_ui},
        {"PetitIslandMapInit", act_island_map_init},
        {"PetitIslandMapUpdate", act_island_map_update},
        {"PetitAutoWoodcutting", act_auto_woodcutting},
        {"PetitCoastalMicroStep", act_coastal_micro_step},
        {"PetitPlanetBlueprintBuild", act_planet_blueprint_build},
    };
    for (const auto& reg : kActions) {
        if (!MaaAgentServerRegisterCustomAction(reg.name, reg.cb, &runtime)) {
            log_stderr(std::string("注册自定义 Action 失败: ") + reg.name);
            return 1;
        }
    }

    log_diag("已注册 " + std::to_string(std::size(kActions)) +
             " 个自定义 Action，连接 MaaAgentClient identifier=" + identifier);
    if (!MaaAgentServerStartUp(identifier)) {
        log_stderr("MaaAgentServerStartUp 失败");
        return 1;
    }

    std::atomic<bool> join_done{false};
    std::thread stop_watchdog([&join_done]() {
        while (!join_done.load(std::memory_order_relaxed)) {
            if (g_signal_stop.load(std::memory_order_relaxed)) {
                MaaAgentServerShutDown();
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });

    MaaAgentServerJoin();
    join_done.store(true, std::memory_order_relaxed);
    if (stop_watchdog.joinable()) stop_watchdog.join();
    MaaAgentServerShutDown();
    log_diag("Agent 正常退出");
    return 0;
}
