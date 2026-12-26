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

    // Shift-Left RAII 守卫：紧随栈上结果对象（如 PatrolFishingResult / FixedFishingResult）声明，
    // 保证无论正常返回、提前错误退出或异常展开，都在结果对象析构前强制 drain() 排空全部后台结算回调，
    // 从结构上消除回调捕获裸指针悬空导致的 SIGSEGV。
    class ScopedDrain {
    public:
        explicit ScopedDrain(AsyncCatchSettler* settler) noexcept : settler_(settler) {}
        ~ScopedDrain() {
            if (settler_ != nullptr) {
                settler_->drain();
            }
        }
        ScopedDrain(const ScopedDrain&) = delete;
        ScopedDrain& operator=(const ScopedDrain&) = delete;

    private:
        AsyncCatchSettler* settler_ = nullptr;
    };

    Impl* impl() noexcept { return impl_.get(); }

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace petit
