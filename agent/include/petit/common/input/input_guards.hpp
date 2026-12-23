#pragma once

#include <exception>
#include <functional>
#include <string_view>
#include <type_traits>
#include <utility>

namespace petit::common {

// 通用 RAII 作用域退出守卫：支持显式 dismiss，析构绝不向调用方传播异常，
// 可选传入 noexcept 错误记录回调，彻底消除手写 struct Guard + 空 catch(...) {} 样板。
template <typename ExitFn>
class ScopeGuard {
public:
    using ErrorHandler = std::function<void(std::string_view)>;

    explicit ScopeGuard(ExitFn fn, ErrorHandler on_error = {})
        : fn_(std::move(fn)), on_error_(std::move(on_error)), active_(true) {}

    ScopeGuard(const ScopeGuard&) = delete;
    ScopeGuard& operator=(const ScopeGuard&) = delete;

    ScopeGuard(ScopeGuard&& other) noexcept(std::is_nothrow_move_constructible_v<ExitFn>)
        : fn_(std::move(other.fn_)),
          on_error_(std::move(other.on_error_)),
          active_(other.active_) {
        other.active_ = false;
    }

    ~ScopeGuard() noexcept {
        if (!active_) {
            return;
        }
        try {
            fn_();
        } catch (const std::exception& e) {
            report_error(e.what());
        } catch (...) {
            report_error("unknown exception in ScopeGuard destructor");
        }
    }

    void dismiss() noexcept { active_ = false; }
    bool active() const noexcept { return active_; }

private:
    void report_error(std::string_view msg) const noexcept {
        if (!on_error_) {
            return;
        }
        try {
            on_error_(msg);
        } catch (...) {
            // 错误上报器本身失败时不再递归外抛，保证析构 noexcept 契约。
            return;
        }
    }

    ExitFn fn_;
    ErrorHandler on_error_;
    bool active_ = false;
};

template <typename ExitFn>
inline ScopeGuard<std::decay_t<ExitFn>> make_scope_guard(
    ExitFn&& fn,
    std::function<void(std::string_view)> on_error = {}) {
    return ScopeGuard<std::decay_t<ExitFn>>(std::forward<ExitFn>(fn), std::move(on_error));
}

// 触控安全释放守卫：在任意提前 return / 异常退出路径下保证调用 touch->release_all() 防止卡键。
template <typename TouchLike>
class TouchReleaseGuard {
public:
    explicit TouchReleaseGuard(TouchLike* touch) noexcept : touch_(touch) {}

    TouchReleaseGuard(const TouchReleaseGuard&) = delete;
    TouchReleaseGuard& operator=(const TouchReleaseGuard&) = delete;

    ~TouchReleaseGuard() noexcept {
        if (touch_ != nullptr) {
            touch_->release_all();
        }
    }

    void dismiss() noexcept { touch_ = nullptr; }

private:
    TouchLike* touch_ = nullptr;
};

} // namespace petit::common
