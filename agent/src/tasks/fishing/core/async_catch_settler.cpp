#include "async_catch_settler_internal.hpp"
#include "fishing_core.hpp"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace petit {

struct AsyncCatchSettler::Impl {
    static constexpr std::size_t kMaxPendingJobs = 4;

    struct CompletedItem {
        detail::SettleReelResult settled{};
        std::optional<std::string> recorded_name;
        std::function<void(const detail::SettleReelResult&, const std::optional<std::string>&)> apply_fn;
    };

    IOcrProvider* ocr = nullptr;
    std::filesystem::path debug_root;

    mutable std::mutex mu;
    std::function<void(std::string_view)> log_sink;
    std::deque<fishing_core::AsyncCatchJob> queue;
    std::vector<CompletedItem> completed;
    std::condition_variable cv_work;
    std::condition_variable cv_idle;
    bool stopping = false;
    bool busy = false;
    std::thread worker;

    Impl(IOcrProvider* ocr_in,
         std::function<void(std::string_view)> log_in,
         std::filesystem::path debug_root_in)
        : ocr(ocr_in),
          debug_root(std::move(debug_root_in)),
          log_sink(std::move(log_in)) {
        worker = std::thread([this]() { run_loop(); });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lk(mu);
            stopping = true;
        }
        cv_work.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
        poll_apply_completed();
    }

    void update_log_sink(std::function<void(std::string_view)> log_in) {
        std::lock_guard<std::mutex> lk(mu);
        log_sink = std::move(log_in);
    }

    void submit(fishing_core::AsyncCatchJob job) {
        // 确保离线工作线程绝不触发任何实时抓帧或睡眠轮询。
        job.settle_opts.max_post_wait_s = 0.0;
        job.settle_opts.can_continue = nullptr;
        {
            std::unique_lock<std::mutex> lk(mu);
            cv_idle.wait(lk, [&]() { return stopping || queue.size() < kMaxPendingJobs; });
            if (stopping) return;
            queue.push_back(std::move(job));
        }
        cv_work.notify_one();
    }

    void poll_apply_completed() {
        std::vector<CompletedItem> ready;
        {
            std::lock_guard<std::mutex> lk(mu);
            ready.swap(completed);
        }
        for (auto& item : ready) {
            if (item.apply_fn) {
                item.apply_fn(item.settled, item.recorded_name);
            }
        }
    }

    void drain() {
        {
            std::unique_lock<std::mutex> lk(mu);
            cv_idle.wait(lk, [&]() { return queue.empty() && !busy; });
        }
        poll_apply_completed();
    }

    std::size_t pending_count() const {
        std::lock_guard<std::mutex> lk(mu);
        return queue.size() + (busy ? 1u : 0u);
    }

private:
    void run_loop() {
        while (true) {
            fishing_core::AsyncCatchJob job{};
            std::function<void(std::string_view)> log_copy;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv_work.wait(lk, [&]() { return stopping || !queue.empty(); });
                if (queue.empty()) {
                    if (stopping) break;
                    continue;
                }
                job = std::move(queue.front());
                queue.pop_front();
                busy = true;
                log_copy = log_sink;
            }

            TaskContext wctx{};
            wctx.ocr = ocr;
            wctx.mapper = &job.mapper;
            wctx.log = log_copy;
            wctx.debug_root = debug_root;
            if (job.settle_opts.harvest_catalog == nullptr && job.harvest_catalog != nullptr) {
                job.settle_opts.harvest_catalog = job.harvest_catalog.get();
            }

            const detail::SettleReelResult settled =
                detail::settle_reel_outcome_offline_ocr(wctx, job.rr, job.settle_opts);

            std::optional<std::string> recorded_name;
            if (settled.outcome == detail::SettledReelOutcome::Caught) {
                const bool has_name = job.ocr_catch_name && settled.fish_name.has_value() && !settled.fish_name->empty();
                if (has_name) {
                    recorded_name = *settled.fish_name;
                }
                const std::string base_name = has_name ? *recorded_name : std::string("未知渔获");
                const std::string display_name =
                    settled.is_radiant ? (std::string("【焕彩】") + base_name) : base_name;
                fishing_core::save_settled_radiant_screenshot(
                    wctx, job.radiant_cfg, job.rr, settled, recorded_name, job.mode);
                detail::emit_ok(wctx, job.log_prefix + display_name + job.log_suffix);
                if (job.emit_metrics) {
                    fishing_core::emit_settled_fish_catch_metric(
                        wctx, job.task, job.mode, job.session_id,
                        settled, recorded_name, job.is_gold_shadow,
                        job.casts, job.catches, job.red_events, job.eats,
                        job.escaped, job.bite_timeouts, job.reel_timeouts,
                        job.timeouts, job.duration_s);
                }
                if (settled.is_radiant) {
                    detail::emit_radiant_catch_alert(
                        wctx, job.task, job.mode, recorded_name.value_or(""), job.casts);
                }
            } else {
                detail::emit_warn(
                    wctx,
                    (settled.confirmed_by_line_snap_ocr
                        ? std::string("异步渔获复核检测到断线/脱钩提示，已自动回退本竿计数")
                        : std::string("异步渔获复核判定为非本人吐司或无效渔获，已自动回退本竿计数")) +
                    " [toast_n=" + std::to_string(job.rr.catch_toast_frames.size()) +
                    " snap_n=" + std::to_string(job.rr.snap_check_crops.size()) +
                    " pop_in=" + std::to_string(job.rr.saw_toast_visual_pop_in ? 1 : 0) +
                    " near_red=" + std::to_string(job.rr.ended_near_red_tension ? 1 : 0) + "]");
            }

            {
                std::lock_guard<std::mutex> lk(mu);
                completed.push_back(CompletedItem{
                    settled,
                    std::move(recorded_name),
                    std::move(job.on_main_thread_apply),
                });
                busy = false;
            }
            cv_idle.notify_all();
        }
    }
};

AsyncCatchSettler::AsyncCatchSettler(IOcrProvider* ocr,
                                     std::function<void(std::string_view)> log,
                                     std::filesystem::path debug_root)
    : impl_(std::make_unique<Impl>(ocr, std::move(log), std::move(debug_root))) {}

AsyncCatchSettler::~AsyncCatchSettler() = default;

void AsyncCatchSettler::update_log_sink(std::function<void(std::string_view)> log) {
    if (impl_) impl_->update_log_sink(std::move(log));
}

void AsyncCatchSettler::poll_apply_completed() {
    if (impl_) impl_->poll_apply_completed();
}

void AsyncCatchSettler::drain() {
    if (impl_) impl_->drain();
}

std::size_t AsyncCatchSettler::pending_count() const {
    return impl_ ? impl_->pending_count() : 0u;
}

namespace fishing_core {

bool can_submit_async_catch_job(const TaskContext& ctx,
                                const ReelResult& rr,
                                const detail::SettleReelOptions& sopts) noexcept {
    if (ctx.async_catch_settler == nullptr || ctx.mapper == nullptr) {
        return false;
    }
    // 严格模式且显式关闭视觉吐司兜底时，必须走同步结算保留 max_post_wait_s 补抓帧窗，避免淡入初期误回退合法渔获。
    if (sopts.strict_pond_result && !sopts.allow_visual_toast_fallback) {
        return false;
    }
    if (rr.outcome != ReelOutcome::Caught) {
        return false;
    }
    if (!rr.saw_toast_visual_pop_in || rr.ended_near_red_tension) {
        return false;
    }
    return !rr.catch_toast_frames.empty() || !rr.end_frame.empty();
}

void submit_async_catch_job(AsyncCatchSettler& settler, AsyncCatchJob job) {
    if (auto* p = settler.impl()) {
        p->submit(std::move(job));
    }
}

} // namespace fishing_core

} // namespace petit
