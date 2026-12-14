#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace petit {

// 跨平台 ONNX Runtime C API (v17) 进程级动态加载单例。
// 不在编译/链接期依赖 onnxruntime，库缺失时 available() 返回 false 优雅降级。
class OrtRuntime {
public:
    static OrtRuntime& instance();

    OrtRuntime(const OrtRuntime&) = delete;
    OrtRuntime& operator=(const OrtRuntime&) = delete;

    bool available() const noexcept;
    std::uint32_t api_version() const noexcept;
    const std::string& version_string() const noexcept;
    const std::string& last_error() const noexcept;

private:
    friend class OrtSession;

    struct Impl;
    OrtRuntime();
    ~OrtRuntime();

    std::unique_ptr<Impl> impl_;
};

// 线程安全 ONNX Runtime 推理会话封装（零 OpenCV 依赖，RAII 管理全部 ORT 句柄）。
class OrtSession {
public:
    OrtSession();
    ~OrtSession();

    OrtSession(const OrtSession&) = delete;
    OrtSession& operator=(const OrtSession&) = delete;
    OrtSession(OrtSession&& other) noexcept;
    OrtSession& operator=(OrtSession&& other) noexcept;

    bool load(const std::filesystem::path& model_path,
              int intra_threads = 2,
              std::string* err_out = nullptr);

    void reset() noexcept;
    bool loaded() const noexcept;
    bool using_xnnpack() const noexcept;
    int intra_threads() const noexcept;

    bool run_float(const char* input_name,
                   const float* input_data,
                   const std::vector<int64_t>& input_shape,
                   const char* output_name,
                   std::vector<float>& out_data,
                   std::vector<int64_t>& out_shape,
                   std::string* err_out = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    mutable std::mutex mutex_;
};

} // namespace petit
