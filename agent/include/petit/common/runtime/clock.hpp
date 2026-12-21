#pragma once

namespace petit {

// 统一单调时钟接口（归属 L0 petit_common，供触控调度、服务与各业务任务共享，离线单测可注入虚拟时钟）。
class IClock {
public:
    virtual ~IClock() = default;
    virtual double now_s() const = 0;
    virtual void sleep_s(double seconds) = 0;
};

} // namespace petit
