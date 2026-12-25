#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>

namespace petit {

class IOcrProvider;

// 单工作线程异步渔获 OCR 结算器（RAII 生命周期）：
// 正常上鱼（收线期已视觉确认左栏吐司弹出且非红线爆张力）在主线程零等待放行下一竿，
// 由后台线程利用已截好的吐司裁剪帧异步跑 PP-OCRv6、落盘焕彩截图并发射鱼获指标；
// 析构或任务结束前强制 drain() 排空并将计数回填到主线程，保证零数据竞争、零悬空指针。
class AsyncCatchSettler {
public:
    struct Impl;

    AsyncCatchSettler(IOcrProvider* ocr,
                      std::function<void(std::string_view)> log,
                      std::filesystem::path debug_root = {});
    ~AsyncCatchSettler();

    AsyncCatchSettler(const AsyncCatchSettler&) = delete;
    AsyncCatchSettler& operator=(const AsyncCatchSettler&) = delete;

    void update_log_sink(std::function<void(std::string_view)> log);
    void poll_apply_completed();
    void drain();
    [[nodiscard]] std::size_t pending_count() const;

    Impl* impl() noexcept { return impl_.get(); }

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace petit
