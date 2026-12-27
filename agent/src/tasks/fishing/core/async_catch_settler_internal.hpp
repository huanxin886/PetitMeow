#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "petit/async_catch_settler.hpp"
#include "fishing_metrics.hpp"

namespace petit::fishing_core {

struct AsyncCatchJob {
    ReelResult rr{};
    detail::SettleReelOptions settle_opts{};
    std::shared_ptr<const HarvestCatalog> harvest_catalog;
    CoordMapper mapper{1280, 720};
    bool ocr_catch_name = true;
    RadiantScreenshotConfig radiant_cfg{};
    std::string task;
    std::string mode;
    std::string session_id;
    std::string log_prefix;
    std::string log_suffix;
    bool is_gold_shadow = false;
    bool emit_metrics = true;
    int casts = 0;
    int catches = 0;
    int red_events = 0;
    int eats = 0;
    int escaped = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;
    int timeouts = 0;
    double duration_s = 0.0;
    // 仅在主线程 poll_apply_completed() / drain() 期间执行，杜绝对 out 的跨线程写竞争。
    std::function<void(const detail::SettleReelResult&, const std::optional<std::string>&)> on_main_thread_apply;
};

bool can_submit_async_catch_job(const TaskContext& ctx,
                                const ReelResult& rr,
                                const detail::SettleReelOptions& sopts) noexcept;

void submit_async_catch_job(AsyncCatchSettler& settler, AsyncCatchJob job);

} // namespace petit::fishing_core
