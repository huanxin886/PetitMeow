#include "petit/ncnn_session.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/cpu_affinity.hpp"
#include "petit/model_metrics.hpp"

#ifndef _WIN32
#include <dlfcn.h>
#include <pthread.h>
#endif

namespace petit {
namespace {

// 严格对齐标准 Tencent/ncnn c_api.h 不透明句柄定义（零外部头文件依赖）。
struct __ncnn_allocator_t;
using ncnn_allocator_t = __ncnn_allocator_t*;
struct __ncnn_option_t;
using ncnn_option_t = __ncnn_option_t*;
struct __ncnn_net_t;
using ncnn_net_t = __ncnn_net_t*;
struct __ncnn_mat_t;
using ncnn_mat_t = __ncnn_mat_t*;
struct __ncnn_extractor_t;
using ncnn_extractor_t = __ncnn_extractor_t*;

// 探针输出元素硬上限（64 MB float32），防止损坏模型触发异常大分配或 OOM。
constexpr std::size_t kMaxProbeOutputElements = 16u * 1024u * 1024u;
constexpr int kMaxSpatialDim = 8192;

// 防止进程退出阶段静态存储期 NcnnSession 晚于 NcnnRuntime 析构时触碰已卸载的动态库。
std::atomic<bool> g_ncnn_runtime_alive{false};

// 进程级常驻状态：有意永不析构，避免进程退出执行静态析构时销毁正被 detached 线程等待的 mutex/cv 引发 UB 或死锁。
struct OpenMpPinState {
    std::mutex state_mu;
    bool pinned = false;
    std::mutex park_mu;
    std::condition_variable park_cv;
    bool park_release = false;
};

OpenMpPinState& openmp_pin_state() noexcept {
    static OpenMpPinState* const s = new OpenMpPinState();
    return *s;
}

struct NcnnCApiTable {
    const char* (*version)() = nullptr;
    int (*omp_get_max_threads)() = nullptr;

    ncnn_option_t (*option_create)() = nullptr;
    void (*option_destroy)(ncnn_option_t) = nullptr;
    void (*option_set_num_threads)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_fp16_packed)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_fp16_storage)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_fp16_arithmetic)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_int8_packed)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_int8_storage)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_int8_arithmetic)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_packing_layout)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_local_pool_allocator)(ncnn_option_t, int) = nullptr;
    void (*option_set_use_vulkan_compute)(ncnn_option_t, int) = nullptr;

    ncnn_net_t (*net_create)() = nullptr;
    void (*net_destroy)(ncnn_net_t) = nullptr;
    void (*net_clear)(ncnn_net_t) = nullptr;
    void (*net_set_option)(ncnn_net_t, ncnn_option_t) = nullptr;
    int (*net_load_param)(ncnn_net_t, const char*) = nullptr;
    int (*net_load_model)(ncnn_net_t, const char*) = nullptr;
    int (*net_get_input_count)(ncnn_net_t) = nullptr;
    const char* (*net_get_input_name)(ncnn_net_t, int) = nullptr;
    int (*net_get_output_count)(ncnn_net_t) = nullptr;
    const char* (*net_get_output_name)(ncnn_net_t, int) = nullptr;
    int (*net_get_input_index)(ncnn_net_t, int) = nullptr;
    int (*net_get_output_index)(ncnn_net_t, int) = nullptr;

    ncnn_mat_t (*mat_create_3d)(int, int, int, ncnn_allocator_t) = nullptr;
    void (*mat_destroy)(ncnn_mat_t) = nullptr;
    ncnn_mat_t (*mat_from_pixels)(const unsigned char*, int, int, int, int, ncnn_allocator_t) = nullptr;
    ncnn_mat_t (*mat_from_pixels_resize)(const unsigned char*, int, int, int, int, int, int, ncnn_allocator_t) = nullptr;
    void (*mat_substract_mean_normalize)(ncnn_mat_t, const float*, const float*) = nullptr;
    int (*mat_get_dims)(ncnn_mat_t) = nullptr;
    int (*mat_get_w)(ncnn_mat_t) = nullptr;
    int (*mat_get_h)(ncnn_mat_t) = nullptr;
    int (*mat_get_c)(ncnn_mat_t) = nullptr;
    std::size_t (*mat_get_cstep)(ncnn_mat_t) = nullptr;
    void* (*mat_get_data)(ncnn_mat_t) = nullptr;
    void* (*mat_get_channel_data)(ncnn_mat_t, int) = nullptr;
    std::size_t (*mat_get_elemsize)(ncnn_mat_t) = nullptr;
    int (*mat_get_elempack)(ncnn_mat_t) = nullptr;

    ncnn_extractor_t (*extractor_create)(ncnn_net_t) = nullptr;
    void (*extractor_destroy)(ncnn_extractor_t) = nullptr;
    void (*extractor_set_option)(ncnn_extractor_t, ncnn_option_t) = nullptr;
    int (*extractor_input)(ncnn_extractor_t, const char*, ncnn_mat_t) = nullptr;
    int (*extractor_extract)(ncnn_extractor_t, const char*, ncnn_mat_t*) = nullptr;
    int (*extractor_input_index)(ncnn_extractor_t, int, ncnn_mat_t) = nullptr;
    int (*extractor_extract_index)(ncnn_extractor_t, int, ncnn_mat_t*) = nullptr;
};

template <typename HandleT, auto DestroyMember>
class NcnnHandleGuard {
public:
    NcnnHandleGuard(const NcnnCApiTable* api, HandleT ptr = nullptr) noexcept : api_(api), ptr_(ptr) {}
    ~NcnnHandleGuard() { reset(); }

    NcnnHandleGuard(const NcnnHandleGuard&) = delete;
    NcnnHandleGuard& operator=(const NcnnHandleGuard&) = delete;

    [[nodiscard]] HandleT get() const noexcept { return ptr_; }
    [[nodiscard]] HandleT* out_ptr() noexcept {
        reset();
        return &ptr_;
    }

    [[nodiscard]] HandleT release() noexcept {
        HandleT p = ptr_;
        ptr_ = nullptr;
        return p;
    }

    void reset(HandleT next = nullptr) noexcept {
        if (ptr_ != nullptr && api_ != nullptr && (api_->*DestroyMember) != nullptr) {
            (api_->*DestroyMember)(ptr_);
        }
        ptr_ = next;
    }

private:
    const NcnnCApiTable* api_ = nullptr;
    HandleT ptr_ = nullptr;
};

using OptionGuard = NcnnHandleGuard<ncnn_option_t, &NcnnCApiTable::option_destroy>;
using NetGuard = NcnnHandleGuard<ncnn_net_t, &NcnnCApiTable::net_destroy>;
using MatGuard = NcnnHandleGuard<ncnn_mat_t, &NcnnCApiTable::mat_destroy>;
using ExtractorGuard = NcnnHandleGuard<ncnn_extractor_t, &NcnnCApiTable::extractor_destroy>;

bool checked_mul_size(std::size_t a, std::size_t b, std::size_t& out) noexcept {
    if (a == 0u || b == 0u) {
        out = 0u;
        return true;
    }
    if (a > std::numeric_limits<std::size_t>::max() / b) {
        return false;
    }
    out = a * b;
    return true;
}

bool is_non_empty_regular_file(const std::filesystem::path& path, std::string& reason_out) {
    if (path.empty()) {
        reason_out = "empty file path";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        reason_out = "file does not exist or is not regular";
        return false;
    }
    const std::uintmax_t sz = std::filesystem::file_size(path, ec);
    if (ec || sz == 0u) {
        reason_out = "file is empty";
        return false;
    }
    return true;
}

// 从 .param 文本的 Input 层提取静态输入尺寸（0=w 1=h 2=c），供未传探针尺寸时的自检兜底。
bool parse_param_input_dims(const std::filesystem::path& param_path, int& out_w, int& out_h, int& out_c) noexcept {
    std::ifstream ifs(param_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::string line;
    int scanned = 0;
    while (scanned < 64 && std::getline(ifs, line)) {
        ++scanned;
        std::istringstream iss(line);
        std::string op_type;
        if (!(iss >> op_type) || op_type != "Input") {
            continue;
        }
        int w = 0;
        int h = 0;
        int c = 0;
        std::string token;
        while (iss >> token) {
            if (token.rfind("0=", 0) == 0) {
                w = std::atoi(token.c_str() + 2);
            } else if (token.rfind("1=", 0) == 0) {
                h = std::atoi(token.c_str() + 2);
            } else if (token.rfind("2=", 0) == 0) {
                c = std::atoi(token.c_str() + 2);
            }
        }
        if (w > 0 && h > 0 && w <= kMaxSpatialDim && h <= kMaxSpatialDim) {
            out_w = w;
            out_h = h;
            out_c = (c > 0 && c <= 16) ? c : 3;
            return true;
        }
    }
    return false;
}

std::string path_to_utf8_string(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

#ifndef _WIN32
template <typename FnPtr>
bool bind_posix_symbol(void* handle, const char* name, FnPtr& out_fn, bool required, std::string& missing_out) {
    ::dlerror();
    void* sym = ::dlsym(handle, name);
    if (sym == nullptr) {
        if (required) {
            if (!missing_out.empty()) missing_out += ", ";
            missing_out += name;
        }
        out_fn = nullptr;
        return !required;
    }
    static_assert(sizeof(out_fn) == sizeof(sym), "function pointer size mismatch");
    std::memcpy(&out_fn, &sym, sizeof(out_fn));
    return true;
}

bool bind_ncnn_api_table(void* handle, NcnnCApiTable& api, std::string& out_error) {
    std::string missing;
    bool ok = true;
    ok &= bind_posix_symbol(handle, "ncnn_version", api.version, false, missing);
    // 可选绑定静态 libomp 符号（兼容无 OpenMP 构建），用于在独立常驻线程提前钉住 OpenMP 根线程。
    ok &= bind_posix_symbol(handle, "omp_get_max_threads", api.omp_get_max_threads, false, missing);

    ok &= bind_posix_symbol(handle, "ncnn_option_create", api.option_create, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_destroy", api.option_destroy, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_num_threads", api.option_set_num_threads, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_fp16_packed", api.option_set_use_fp16_packed, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_fp16_storage", api.option_set_use_fp16_storage, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_fp16_arithmetic", api.option_set_use_fp16_arithmetic, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_int8_packed", api.option_set_use_int8_packed, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_int8_storage", api.option_set_use_int8_storage, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_int8_arithmetic", api.option_set_use_int8_arithmetic, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_packing_layout", api.option_set_use_packing_layout, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_local_pool_allocator", api.option_set_use_local_pool_allocator, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_option_set_use_vulkan_compute", api.option_set_use_vulkan_compute, true, missing);

    ok &= bind_posix_symbol(handle, "ncnn_net_create", api.net_create, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_destroy", api.net_destroy, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_clear", api.net_clear, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_set_option", api.net_set_option, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_load_param", api.net_load_param, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_load_model", api.net_load_model, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_get_input_count", api.net_get_input_count, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_get_input_name", api.net_get_input_name, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_get_output_count", api.net_get_output_count, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_get_output_name", api.net_get_output_name, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_get_input_index", api.net_get_input_index, false, missing);
    ok &= bind_posix_symbol(handle, "ncnn_net_get_output_index", api.net_get_output_index, false, missing);

    ok &= bind_posix_symbol(handle, "ncnn_mat_create_3d", api.mat_create_3d, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_destroy", api.mat_destroy, true, missing);
    // NCNN_PIXEL 辅助符号按可选绑定，兼容未来 NCNN_PIXEL=OFF 裁剪版 libncnn.so。
    ok &= bind_posix_symbol(handle, "ncnn_mat_from_pixels", api.mat_from_pixels, false, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_from_pixels_resize", api.mat_from_pixels_resize, false, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_substract_mean_normalize", api.mat_substract_mean_normalize, false, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_dims", api.mat_get_dims, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_w", api.mat_get_w, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_h", api.mat_get_h, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_c", api.mat_get_c, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_cstep", api.mat_get_cstep, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_data", api.mat_get_data, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_channel_data", api.mat_get_channel_data, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_elemsize", api.mat_get_elemsize, false, missing);
    ok &= bind_posix_symbol(handle, "ncnn_mat_get_elempack", api.mat_get_elempack, false, missing);

    ok &= bind_posix_symbol(handle, "ncnn_extractor_create", api.extractor_create, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_extractor_destroy", api.extractor_destroy, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_extractor_set_option", api.extractor_set_option, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_extractor_input", api.extractor_input, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_extractor_extract", api.extractor_extract, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_extractor_input_index", api.extractor_input_index, true, missing);
    ok &= bind_posix_symbol(handle, "ncnn_extractor_extract_index", api.extractor_extract_index, true, missing);

    if (!ok) {
        out_error = "libncnn.so missing required C-API symbols: " + missing;
        return false;
    }
    return true;
}

bool load_ncnn_library_posix(void*& out_handle,
                             bool& out_owns_handle,
                             NcnnCApiTable& out_api,
                             std::string& out_error) {
    out_handle = nullptr;
    out_owns_handle = false;
    out_api = {};

    if (const auto env_lib = common::get_runtime_env("PETIT_NCNN_LIB");
        env_lib.has_value() && !env_lib->empty()) {
        ::dlerror();
        void* handle = ::dlopen(env_lib->c_str(), RTLD_NOW | RTLD_LOCAL);
        if (handle == nullptr) {
            const char* err = ::dlerror();
            out_error = std::string("failed to dlopen PETIT_NCNN_LIB='") + *env_lib + "': " +
                        (err != nullptr ? err : "unknown error");
            return false;
        }
        if (!bind_ncnn_api_table(handle, out_api, out_error)) {
            ::dlclose(handle);
            return false;
        }
        out_handle = handle;
        out_owns_handle = true;
        return true;
    }

    // 优先尝试当前进程符号空间（若宿主已加载 libncnn.so 则零重复加载）。
    if (void* self_handle = ::dlopen(nullptr, RTLD_NOW); self_handle != nullptr) {
        NcnnCApiTable probe_api{};
        std::string ignored_err;
        if (bind_ncnn_api_table(self_handle, probe_api, ignored_err)) {
            ::dlclose(self_handle);
            out_handle = nullptr;
            out_owns_handle = false;
            out_api = probe_api;
            return true;
        }
        ::dlclose(self_handle);
    }

    ::dlerror();
    void* handle = ::dlopen("libncnn.so", RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        const char* err = ::dlerror();
        out_error = std::string("dlopen(libncnn.so) failed: ") + (err != nullptr ? err : "not found");
        return false;
    }
    if (!bind_ncnn_api_table(handle, out_api, out_error)) {
        ::dlclose(handle);
        return false;
    }
    out_handle = handle;
    out_owns_handle = true;
    return true;
}
#endif

// 将 NCNN 输出 Mat 安全拷贝为紧密排列的 float32 数组，严禁假设 cstep == w * h。
Result<void> copy_ncnn_mat_to_compact_floats(const NcnnCApiTable& api,
                                             ncnn_mat_t mat,
                                             std::vector<float>& out_buf,
                                             std::vector<int64_t>& out_shape,
                                             std::size_t max_elements) {
    if (mat == nullptr) {
        return Result<void>::failure(ErrorCode::ModelInferFailed, "ncnn extracted null mat");
    }
    if (api.mat_get_elemsize != nullptr) {
        const std::size_t elemsize = api.mat_get_elemsize(mat);
        if (elemsize != sizeof(float)) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch,
                                         "unexpected ncnn output elemsize=" + std::to_string(elemsize));
        }
    }
    if (api.mat_get_elempack != nullptr) {
        const int elempack = api.mat_get_elempack(mat);
        if (elempack != 1) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch,
                                         "unexpected ncnn output elempack=" + std::to_string(elempack));
        }
    }

    const int dims = api.mat_get_dims(mat);
    const int w = api.mat_get_w(mat);
    const int h = api.mat_get_h(mat);
    const int c = api.mat_get_c(mat);

    if (dims == 3) {
        if (w <= 0 || h <= 0 || c <= 0) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "invalid ncnn 3D output dims");
        }
        std::size_t plane = 0u;
        std::size_t total = 0u;
        if (!checked_mul_size(static_cast<std::size_t>(w), static_cast<std::size_t>(h), plane) ||
            !checked_mul_size(plane, static_cast<std::size_t>(c), total) ||
            total == 0u || (max_elements > 0u && total > max_elements)) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn 3D output size out of bounds");
        }
        const std::size_t cstep = api.mat_get_cstep(mat);
        if (cstep < plane) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn 3D output cstep smaller than w*h");
        }
        out_buf.resize(total);
        for (int ch = 0; ch < c; ++ch) {
            const void* ch_ptr = api.mat_get_channel_data(mat, ch);
            if (ch_ptr == nullptr) {
                return Result<void>::failure(ErrorCode::ModelInferFailed, "ncnn output channel data is null");
            }
            std::memcpy(out_buf.data() + static_cast<std::size_t>(ch) * plane,
                        ch_ptr,
                        plane * sizeof(float));
        }
        out_shape = {1, static_cast<int64_t>(c), static_cast<int64_t>(h), static_cast<int64_t>(w)};
        return Result<void>::success();
    }

    if (dims == 2) {
        if (w <= 0 || h <= 0) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "invalid ncnn 2D output dims");
        }
        std::size_t total = 0u;
        if (!checked_mul_size(static_cast<std::size_t>(w), static_cast<std::size_t>(h), total) ||
            total == 0u || (max_elements > 0u && total > max_elements)) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn 2D output size out of bounds");
        }
        const void* raw = api.mat_get_data(mat);
        if (raw == nullptr) {
            return Result<void>::failure(ErrorCode::ModelInferFailed, "ncnn 2D output data is null");
        }
        out_buf.resize(total);
        std::memcpy(out_buf.data(), raw, total * sizeof(float));
        out_shape = {1, static_cast<int64_t>(h), static_cast<int64_t>(w)};
        return Result<void>::success();
    }

    if (dims == 1) {
        if (w <= 0) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "invalid ncnn 1D output dims");
        }
        const std::size_t total = static_cast<std::size_t>(w);
        if (max_elements > 0u && total > max_elements) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn 1D output size out of bounds");
        }
        const void* raw = api.mat_get_data(mat);
        if (raw == nullptr) {
            return Result<void>::failure(ErrorCode::ModelInferFailed, "ncnn 1D output data is null");
        }
        out_buf.resize(total);
        std::memcpy(out_buf.data(), raw, total * sizeof(float));
        out_shape = {1, static_cast<int64_t>(w)};
        return Result<void>::success();
    }

    return Result<void>::failure(ErrorCode::ModelShapeMismatch,
                                 "unsupported ncnn output dims=" + std::to_string(dims));
}

// 构造符合 NCNN cstep 16 字节对齐的 3D 输入 Mat 并逐通道安全写入紧凑 CHW float 数据。
Result<ncnn_mat_t> make_ncnn_input_mat_3d(const NcnnCApiTable& api,
                                          const float* input_data,
                                          int w,
                                          int h,
                                          int c) {
    if (input_data == nullptr || w <= 0 || h <= 0 || c <= 0) {
        return Result<ncnn_mat_t>::failure(ErrorCode::ModelShapeMismatch, "invalid ncnn input tensor arguments");
    }
    std::size_t plane = 0u;
    std::size_t total = 0u;
    if (!checked_mul_size(static_cast<std::size_t>(w), static_cast<std::size_t>(h), plane) ||
        !checked_mul_size(plane, static_cast<std::size_t>(c), total) || total == 0u) {
        return Result<ncnn_mat_t>::failure(ErrorCode::ModelShapeMismatch, "ncnn input tensor size overflow");
    }
    MatGuard mat(&api, api.mat_create_3d(w, h, c, nullptr));
    if (mat.get() == nullptr) {
        return Result<ncnn_mat_t>::failure(ErrorCode::ModelInferFailed, "ncnn_mat_create_3d failed");
    }
    const std::size_t cstep = api.mat_get_cstep(mat.get());
    if (cstep < plane) {
        return Result<ncnn_mat_t>::failure(ErrorCode::ModelInferFailed, "ncnn input mat cstep smaller than w*h");
    }
    for (int ch = 0; ch < c; ++ch) {
        void* dst = api.mat_get_channel_data(mat.get(), ch);
        if (dst == nullptr) {
            return Result<ncnn_mat_t>::failure(ErrorCode::ModelInferFailed, "ncnn input channel data is null");
        }
        std::memcpy(dst, input_data + static_cast<std::size_t>(ch) * plane, plane * sizeof(float));
    }
    return Result<ncnn_mat_t>::success(mat.release());
}

Result<void> run_ncnn_net_once(const NcnnCApiTable& api,
                               ncnn_net_t net,
                               const std::string& resolved_in_name,
                               int resolved_in_index,
                               const std::string& resolved_out_name,
                               int resolved_out_index,
                               const float* input_data,
                               int in_w,
                               int in_h,
                               int in_c,
                               std::vector<float>& out_buf,
                               std::vector<int64_t>& out_shape,
                               std::size_t max_out_elements) {
    auto in_mat_res = make_ncnn_input_mat_3d(api, input_data, in_w, in_h, in_c);
    if (!in_mat_res.ok()) {
        return Result<void>::failure(in_mat_res.code, std::move(in_mat_res.error));
    }
    MatGuard in_mat(&api, in_mat_res.value);

    ExtractorGuard ex(&api, api.extractor_create(net));
    if (ex.get() == nullptr) {
        return Result<void>::failure(ErrorCode::ModelInferFailed, "ncnn_extractor_create failed");
    }

    int rc_in = -1;
    if (!resolved_in_name.empty()) {
        rc_in = api.extractor_input(ex.get(), resolved_in_name.c_str(), in_mat.get());
    } else if (resolved_in_index >= 0) {
        rc_in = api.extractor_input_index(ex.get(), resolved_in_index, in_mat.get());
    }
    if (rc_in != 0) {
        return Result<void>::failure(ErrorCode::ModelInferFailed,
                                     "ncnn_extractor_input failed (rc=" + std::to_string(rc_in) + ")");
    }

    MatGuard out_mat(&api);
    int rc_out = -1;
    if (!resolved_out_name.empty()) {
        rc_out = api.extractor_extract(ex.get(), resolved_out_name.c_str(), out_mat.out_ptr());
    } else if (resolved_out_index >= 0) {
        rc_out = api.extractor_extract_index(ex.get(), resolved_out_index, out_mat.out_ptr());
    }
    if (rc_out != 0) {
        return Result<void>::failure(ErrorCode::ModelInferFailed,
                                     "ncnn_extractor_extract failed (rc=" + std::to_string(rc_out) + ")");
    }

    return copy_ncnn_mat_to_compact_floats(api, out_mat.get(), out_buf, out_shape, max_out_elements);
}

Result<void> run_ncnn_net_multi_once(const NcnnCApiTable& api,
                                     ncnn_net_t net,
                                     const std::string& resolved_in_name,
                                     int resolved_in_index,
                                     const std::vector<std::pair<std::string, int>>& resolved_outputs,
                                     const float* input_data,
                                     int in_w,
                                     int in_h,
                                     int in_c,
                                     const NcnnSession::MultiOutputTarget* targets,
                                     std::size_t max_out_elements) {
    if (resolved_outputs.empty() || targets == nullptr) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn multi-output targets empty");
    }
    auto in_mat_res = make_ncnn_input_mat_3d(api, input_data, in_w, in_h, in_c);
    if (!in_mat_res.ok()) {
        return Result<void>::failure(in_mat_res.code, std::move(in_mat_res.error));
    }
    MatGuard in_mat(&api, in_mat_res.value);

    ExtractorGuard ex(&api, api.extractor_create(net));
    if (ex.get() == nullptr) {
        return Result<void>::failure(ErrorCode::ModelInferFailed, "ncnn_extractor_create failed");
    }

    int rc_in = -1;
    if (!resolved_in_name.empty()) {
        rc_in = api.extractor_input(ex.get(), resolved_in_name.c_str(), in_mat.get());
    } else if (resolved_in_index >= 0) {
        rc_in = api.extractor_input_index(ex.get(), resolved_in_index, in_mat.get());
    }
    if (rc_in != 0) {
        return Result<void>::failure(ErrorCode::ModelInferFailed,
                                     "ncnn_extractor_input failed (rc=" + std::to_string(rc_in) + ")");
    }

    for (std::size_t i = 0; i < resolved_outputs.size(); ++i) {
        if (targets[i].out_buf == nullptr || targets[i].out_shape == nullptr) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn multi-output buffer pointer is null");
        }
        MatGuard out_mat(&api);
        int rc_out = -1;
        if (!resolved_outputs[i].first.empty()) {
            rc_out = api.extractor_extract(ex.get(), resolved_outputs[i].first.c_str(), out_mat.out_ptr());
        } else if (resolved_outputs[i].second >= 0) {
            rc_out = api.extractor_extract_index(ex.get(), resolved_outputs[i].second, out_mat.out_ptr());
        }
        if (rc_out != 0) {
            return Result<void>::failure(ErrorCode::ModelInferFailed,
                                         "ncnn_extractor_extract[" + std::to_string(i) +
                                             "] failed (rc=" + std::to_string(rc_out) + ")");
        }
        auto copy_res = copy_ncnn_mat_to_compact_floats(
            api, out_mat.get(), *targets[i].out_buf, *targets[i].out_shape, max_out_elements);
        if (!copy_res.ok()) {
            return copy_res;
        }
    }
    return Result<void>::success();
}

void resolve_blob_target(const char* requested_name,
                         const std::vector<std::string>& known_names,
                         const std::vector<int>& known_indexes,
                         std::string& out_name,
                         int& out_index,
                         std::size_t fallback_index = 0u) {
    out_name.clear();
    out_index = -1;
    if (requested_name != nullptr && requested_name[0] != '\0') {
        const std::string_view req(requested_name);
        for (std::size_t i = 0; i < known_names.size(); ++i) {
            if (known_names[i] == req) {
                out_name = known_names[i];
                if (i < known_indexes.size()) {
                    out_index = known_indexes[i];
                }
                return;
            }
        }
    }
    // PNNX 导出模型默认 blob 名常为 in0 / out0 / out1 / out2，未命中调用方别名时按 fallback_index 安全回退。
    if (fallback_index < known_names.size() && !known_names[fallback_index].empty()) {
        out_name = known_names[fallback_index];
    }
    if (fallback_index < known_indexes.size()) {
        out_index = known_indexes[fallback_index];
    }
}

} // namespace

// ============================================================================
// OpenMP 根线程进程级钉住
// ============================================================================

bool pin_openmp_runtime_once(int (*omp_init_fn)()) noexcept {
    if (omp_init_fn == nullptr) {
        return false;
    }
    try {
        auto& st = openmp_pin_state();
        std::lock_guard<std::mutex> lk(st.state_mu);
        if (st.pinned) {
            return true;
        }
        struct InitSync {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
        };
        auto sync = std::make_shared<InitSync>();
        std::thread pin_thread([omp_init_fn, sync, &st]() mutable noexcept {
#if defined(__linux__) || defined(__ANDROID__)
            ::pthread_setname_np(::pthread_self(), "petit_omp_pin");
#elif defined(__APPLE__)
            ::pthread_setname_np("petit_omp_pin");
#endif
            try {
                (void)omp_init_fn();
            } catch (...) {
            }
            try {
                {
                    std::lock_guard<std::mutex> done_lk(sync->mu);
                    sync->done = true;
                }
                sync->cv.notify_one();
                // 通知完成后立刻释放共享同步对象，常驻线程永久阻塞在永不销毁的堆上条件变量，
                // 确保静态 libomp 根线程在进程存活期间永不退出。
                sync.reset();
                std::unique_lock<std::mutex> park_lk(st.park_mu);
                st.park_cv.wait(park_lk, [&st]() noexcept { return st.park_release; });
            } catch (...) {
            }
        });
        pin_thread.detach();
        {
            std::unique_lock<std::mutex> wait_lk(sync->mu);
            sync->cv.wait(wait_lk, [&sync]() noexcept { return sync->done; });
        }
        st.pinned = true;
        return true;
    } catch (...) {
        return false;
    }
}

// ============================================================================
// NcnnRuntime
// ============================================================================

struct NcnnRuntime::Impl {
    void* lib_handle = nullptr;
    bool owns_handle = false;
    bool omp_pinned = false;
    bool available = false;
    NcnnCApiTable api{};
    std::string version;
    std::string last_error;
};

NcnnRuntime& NcnnRuntime::instance() {
    static NcnnRuntime inst;
    return inst;
}

NcnnRuntime::NcnnRuntime() : impl_(std::make_unique<Impl>()) {
#ifdef _WIN32
    impl_->available = false;
    impl_->last_error = "libncnn.so unavailable on Windows host";
#else
    if (load_ncnn_library_posix(impl_->lib_handle, impl_->owns_handle, impl_->api, impl_->last_error)) {
        // 在任何 ncnn::Net::load_model 触发 OpenMP 前，先在常驻根线程上钉住静态 libomp。
        if (impl_->api.omp_get_max_threads != nullptr) {
            impl_->omp_pinned = pin_openmp_runtime_once(impl_->api.omp_get_max_threads);
        }
        impl_->available = true;
        if (impl_->api.version != nullptr) {
            const char* ver = impl_->api.version();
            if (ver != nullptr && ver[0] != '\0') {
                impl_->version = ver;
            }
        }
        if (impl_->version.empty()) {
            impl_->version = "unknown";
        }
        impl_->last_error.clear();
    }
#endif
    g_ncnn_runtime_alive.store(true, std::memory_order_release);
}

NcnnRuntime::~NcnnRuntime() {
    g_ncnn_runtime_alive.store(false, std::memory_order_release);
#ifndef _WIN32
    // 若常驻线程已钉住 libncnn.so 内的静态 libomp，严禁 dlclose 卸载仍在被占用的动态库。
    if (impl_ && impl_->owns_handle && impl_->lib_handle != nullptr && !impl_->omp_pinned) {
        ::dlclose(impl_->lib_handle);
        impl_->lib_handle = nullptr;
    }
#endif
}

bool NcnnRuntime::available() const noexcept {
    return impl_ && impl_->available;
}

bool NcnnRuntime::omp_pinned() const noexcept {
    return impl_ && impl_->omp_pinned;
}

const std::string& NcnnRuntime::version_string() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->version : kEmpty;
}

const std::string& NcnnRuntime::last_error() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->last_error : kEmpty;
}

// ============================================================================
// NcnnSession
// ============================================================================

struct NcnnSession::Impl {
    const NcnnCApiTable* api = nullptr;
    ncnn_net_t net = nullptr;
    int intra_threads = 1;
    bool fp16_active = false;
    std::string model_name;
    std::vector<std::string> input_names;
    std::vector<std::string> output_names;
    std::vector<int> input_indexes;
    std::vector<int> output_indexes;
    std::vector<int64_t> input_shape;
    std::vector<int64_t> output_shape;

    void destroy_net() noexcept {
        if (net != nullptr && api != nullptr && g_ncnn_runtime_alive.load(std::memory_order_acquire)) {
            if (api->net_clear != nullptr) {
                api->net_clear(net);
            }
            if (api->net_destroy != nullptr) {
                api->net_destroy(net);
            }
        }
        net = nullptr;
        api = nullptr;
        intra_threads = 1;
        fp16_active = false;
        model_name.clear();
        input_names.clear();
        output_names.clear();
        input_indexes.clear();
        output_indexes.clear();
        input_shape.clear();
        output_shape.clear();
    }

    ~Impl() { destroy_net(); }
};

NcnnSession::NcnnSession() : impl_(std::make_unique<Impl>()) {}

NcnnSession::~NcnnSession() {
    reset();
}

NcnnSession::NcnnSession(NcnnSession&& other) noexcept {
    std::lock_guard<std::mutex> lk(other.mutex_);
    impl_ = std::move(other.impl_);
    loaded_flag_.store(other.loaded_flag_.exchange(false, std::memory_order_acq_rel),
                       std::memory_order_release);
    outcome_hook_ = other.outcome_hook_;
    outcome_ctx_ = other.outcome_ctx_;
    other.outcome_hook_ = nullptr;
    other.outcome_ctx_ = nullptr;
    other.impl_ = std::make_unique<Impl>();
}

NcnnSession& NcnnSession::operator=(NcnnSession&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    std::scoped_lock lk(mutex_, other.mutex_);
    if (impl_) {
        impl_->destroy_net();
    }
    impl_ = std::move(other.impl_);
    loaded_flag_.store(other.loaded_flag_.exchange(false, std::memory_order_acq_rel),
                       std::memory_order_release);
    outcome_hook_ = other.outcome_hook_;
    outcome_ctx_ = other.outcome_ctx_;
    other.outcome_hook_ = nullptr;
    other.outcome_ctx_ = nullptr;
    other.impl_ = std::make_unique<Impl>();
    return *this;
}

void NcnnSession::set_outcome_hook(OutcomeHook hook, void* ctx) noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    outcome_hook_ = hook;
    outcome_ctx_ = ctx;
}

void NcnnSession::reset() noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    loaded_flag_.store(false, std::memory_order_release);
    if (impl_) {
        impl_->destroy_net();
    }
}

bool NcnnSession::loaded() const noexcept {
    return loaded_flag_.load(std::memory_order_acquire);
}

bool NcnnSession::fp16_enabled() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return impl_ && impl_->net != nullptr && impl_->fp16_active;
}

int NcnnSession::intra_threads() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return (impl_ && impl_->net != nullptr) ? impl_->intra_threads : 0;
}

std::string NcnnSession::model_name() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return impl_ ? impl_->model_name : std::string{};
}

std::vector<int64_t> NcnnSession::input_shape(std::size_t index) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!impl_ || impl_->net == nullptr || index != 0u) {
        return {};
    }
    return impl_->input_shape;
}

std::vector<int64_t> NcnnSession::output_shape(std::size_t index) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!impl_ || impl_->net == nullptr || index != 0u) {
        return {};
    }
    return impl_->output_shape;
}

std::string NcnnSession::input_name(std::size_t index) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!impl_ || impl_->net == nullptr || index >= impl_->input_names.size()) {
        return {};
    }
    return impl_->input_names[index];
}

std::string NcnnSession::output_name(std::size_t index) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!impl_ || impl_->net == nullptr || index >= impl_->output_names.size()) {
        return {};
    }
    return impl_->output_names[index];
}

std::size_t NcnnSession::output_count() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!impl_ || impl_->net == nullptr) {
        return 0u;
    }
    return impl_->output_names.size();
}

Result<void> NcnnSession::load_result(const std::filesystem::path& param_path,
                                      const std::filesystem::path& bin_path,
                                      int intra_threads,
                                      int probe_w,
                                      int probe_h,
                                      int probe_c) {
    auto& rt = NcnnRuntime::instance();
    if (!rt.available()) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     "NCNN runtime unavailable: " + rt.last_error());
    }

    std::string file_err;
    if (!is_non_empty_regular_file(param_path, file_err)) {
        return Result<void>::failure(ErrorCode::ModelFileMissing, "ncnn param invalid: " + file_err);
    }
    if (!is_non_empty_regular_file(bin_path, file_err)) {
        return Result<void>::failure(ErrorCode::ModelFileMissing, "ncnn bin invalid: " + file_err);
    }

    const NcnnCApiTable& api = rt.impl_->api;
    const int safe_threads = std::max(1, intra_threads);

    // 预计算轻量自检探针尺寸：优先尊重 .param 真实静态 Input 尺寸，未声明时使用调用方期望尺寸或 32x32x3。
    int eff_w = 0;
    int eff_h = 0;
    int eff_c = (probe_c > 0 && probe_c <= 16) ? probe_c : 3;
    int parsed_w = 0;
    int parsed_h = 0;
    int parsed_c = 3;
    if (parse_param_input_dims(param_path, parsed_w, parsed_h, parsed_c)) {
        eff_w = parsed_w;
        eff_h = parsed_h;
        eff_c = parsed_c;
    } else if (probe_w > 0 && probe_h > 0) {
        eff_w = probe_w;
        eff_h = probe_h;
    } else {
        eff_w = 32;
        eff_h = 32;
        eff_c = 3;
    }

    std::size_t probe_plane = 0u;
    std::size_t probe_total = 0u;
    if (!checked_mul_size(static_cast<std::size_t>(eff_w), static_cast<std::size_t>(eff_h), probe_plane) ||
        !checked_mul_size(probe_plane, static_cast<std::size_t>(eff_c), probe_total) ||
        probe_total == 0u || probe_total > kMaxProbeOutputElements) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn probe input dims invalid");
    }

    const std::string param_u8 = path_to_utf8_string(param_path);
    const std::string bin_u8 = path_to_utf8_string(bin_path);
    std::vector<float> probe_in(probe_total, 0.5f);

    NetGuard built_net(&api, nullptr);
    bool built_fp16_active = false;
    std::vector<std::string> built_in_names;
    std::vector<std::string> built_out_names;
    std::vector<int> built_in_indexes;
    std::vector<int> built_out_indexes;
    std::vector<int64_t> built_out_shape;

    auto try_build_and_probe = [&](bool enable_fp16) -> Result<void> {
        OptionGuard opt(&api, api.option_create());
        if (opt.get() == nullptr) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "ncnn_option_create failed");
        }

        // 纯 CPU 配置：禁用 Vulkan 杜绝移动端 GPU 驱动兼容风险；启用 packing 与局部内存池降碎片。
        api.option_set_num_threads(opt.get(), safe_threads);
        api.option_set_use_vulkan_compute(opt.get(), 0);
        api.option_set_use_packing_layout(opt.get(), 1);
        api.option_set_use_local_pool_allocator(opt.get(), 1);

        const int fp16_flag = enable_fp16 ? 1 : 0;
        api.option_set_use_fp16_packed(opt.get(), fp16_flag);
        api.option_set_use_fp16_storage(opt.get(), fp16_flag);
        api.option_set_use_fp16_arithmetic(opt.get(), fp16_flag);
#if defined(__aarch64__) || defined(_M_ARM64)
        api.option_set_use_int8_packed(opt.get(), 1);
        api.option_set_use_int8_storage(opt.get(), 1);
        api.option_set_use_int8_arithmetic(opt.get(), 1);
#else
        api.option_set_use_int8_packed(opt.get(), 0);
        api.option_set_use_int8_storage(opt.get(), 0);
        api.option_set_use_int8_arithmetic(opt.get(), 0);
#endif

        NetGuard net(&api, api.net_create());
        if (net.get() == nullptr) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "ncnn_net_create failed");
        }
        // 必须在 load_param / load_model 之前设置 Option，否则权重打包与量化内核选项不生效。
        api.net_set_option(net.get(), opt.get());

        if (const int rc = api.net_load_param(net.get(), param_u8.c_str()); rc != 0) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                         "ncnn_net_load_param failed (rc=" + std::to_string(rc) + ")");
        }
        if (const int rc = api.net_load_model(net.get(), bin_u8.c_str()); rc != 0) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                         "ncnn_net_load_model failed (rc=" + std::to_string(rc) + ")");
        }

        const int in_cnt = api.net_get_input_count(net.get());
        const int out_cnt = api.net_get_output_count(net.get());
        if (in_cnt <= 0 || out_cnt <= 0) {
            return Result<void>::failure(
                ErrorCode::ModelLoadFailed,
                "ncnn model has empty input/output blobs (in=" + std::to_string(in_cnt) +
                    ", out=" + std::to_string(out_cnt) + ")");
        }

        std::vector<std::string> in_names;
        std::vector<int> in_indexes;
        in_names.reserve(static_cast<std::size_t>(in_cnt));
        for (int i = 0; i < in_cnt; ++i) {
            const char* nm = api.net_get_input_name(net.get(), i);
            in_names.emplace_back(nm != nullptr ? nm : "");
            if (api.net_get_input_index != nullptr) {
                in_indexes.push_back(api.net_get_input_index(net.get(), i));
            }
        }

        std::vector<std::string> out_names;
        std::vector<int> out_indexes;
        out_names.reserve(static_cast<std::size_t>(out_cnt));
        for (int i = 0; i < out_cnt; ++i) {
            const char* nm = api.net_get_output_name(net.get(), i);
            out_names.emplace_back(nm != nullptr ? nm : "");
            if (api.net_get_output_index != nullptr) {
                out_indexes.push_back(api.net_get_output_index(net.get(), i));
            }
        }

        if (in_names[0].empty() || out_names[0].empty()) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                         "ncnn model primary input/output name is empty");
        }

        std::vector<std::vector<float>> probe_outs(static_cast<std::size_t>(out_cnt));
        std::vector<std::vector<int64_t>> probe_out_shapes(static_cast<std::size_t>(out_cnt));
        std::vector<std::pair<std::string, int>> probe_targets_resolved;
        std::vector<MultiOutputTarget> probe_targets;
        probe_targets_resolved.reserve(static_cast<std::size_t>(out_cnt));
        probe_targets.reserve(static_cast<std::size_t>(out_cnt));
        for (int i = 0; i < out_cnt; ++i) {
            const std::size_t ui = static_cast<std::size_t>(i);
            const int oidx = (ui < out_indexes.size()) ? out_indexes[ui] : -1;
            probe_targets_resolved.emplace_back(out_names[ui], oidx);
            probe_targets.push_back(MultiOutputTarget{
                out_names[ui].c_str(), ui, &probe_outs[ui], &probe_out_shapes[ui]});
        }
        const int in_idx0 = in_indexes.empty() ? -1 : in_indexes[0];
        const ScopedCpuAffinity probe_affinity;
        auto probe_res = run_ncnn_net_multi_once(api, net.get(), in_names[0], in_idx0, probe_targets_resolved,
                                                 probe_in.data(), eff_w, eff_h, eff_c,
                                                 probe_targets.data(), kMaxProbeOutputElements);
        if (!probe_res.ok()) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                         "ncnn self-probe inference failed: " + probe_res.error);
        }
        for (int i = 0; i < out_cnt; ++i) {
            const std::size_t ui = static_cast<std::size_t>(i);
            if (probe_outs[ui].empty() || probe_out_shapes[ui].empty()) {
                return Result<void>::failure(ErrorCode::ModelShapeMismatch,
                                             "ncnn self-probe produced empty output[" + std::to_string(i) + "]");
            }
            for (float v : probe_outs[ui]) {
                if (!std::isfinite(v)) {
                    return Result<void>::failure(ErrorCode::ModelInferFailed,
                                                 "ncnn self-probe output[" + std::to_string(i) + "] contains NaN/Inf");
                }
            }
        }

        built_net.reset(net.release());
        built_fp16_active = enable_fp16;
        built_in_names = std::move(in_names);
        built_out_names = std::move(out_names);
        built_in_indexes = std::move(in_indexes);
        built_out_indexes = std::move(out_indexes);
        built_out_shape = std::move(probe_out_shapes[0]);
        return Result<void>::success();
    };

#if defined(__aarch64__) || defined(_M_ARM64)
    // ARM64 两级无感自检：默认走原生 FP16 NEON（老旧 ARMv8.0-A 无 asimdhp 或探针溢出时自动降级 FP32-safe）；
    // 若通过 PETIT_NCNN_FP16=0 显式选择 FP32 兼容模式，则跳过 FP16 直走 FP32-safe。
    const bool allow_fp16 = read_ncnn_fp16_from_env();
    auto built = allow_fp16 ? try_build_and_probe(/*enable_fp16=*/true)
                            : try_build_and_probe(/*enable_fp16=*/false);
    if (allow_fp16 && !built.ok()) {
        const std::string fp16_err = built.error;
        built = try_build_and_probe(/*enable_fp16=*/false);
        if (!built.ok()) {
            return Result<void>::failure(built.code,
                                         "ncnn fp16 failed (" + fp16_err + "); fp32-safe fallback failed (" +
                                             built.error + ")");
        }
    } else if (!allow_fp16 && !built.ok()) {
        return Result<void>::failure(built.code, std::move(built.error));
    }
#else
    // x86_64 等模拟器/非 ARM64 架构直接走 FP32-safe，防止老模拟器指令集饱和与精度异常。
    auto built = try_build_and_probe(/*enable_fp16=*/false);
    if (!built.ok()) {
        return Result<void>::failure(built.code, std::move(built.error));
    }
#endif

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!impl_) {
            impl_ = std::make_unique<Impl>();
        }
        impl_->destroy_net();
        impl_->api = &api;
        impl_->net = built_net.release();
        impl_->intra_threads = safe_threads;
        impl_->fp16_active = built_fp16_active;
        impl_->model_name = param_path.filename().string();
        impl_->input_names = std::move(built_in_names);
        impl_->output_names = std::move(built_out_names);
        impl_->input_indexes = std::move(built_in_indexes);
        impl_->output_indexes = std::move(built_out_indexes);
        impl_->input_shape = {1, static_cast<int64_t>(eff_c), static_cast<int64_t>(eff_h), static_cast<int64_t>(eff_w)};
        impl_->output_shape = std::move(built_out_shape);
        loaded_flag_.store(true, std::memory_order_release);
    }
    return Result<void>::success();
}

bool NcnnSession::load(const std::filesystem::path& param_path,
                       const std::filesystem::path& bin_path,
                       int intra_threads,
                       std::string* err_out,
                       int probe_w,
                       int probe_h,
                       int probe_c) {
    auto res = load_result(param_path, bin_path, intra_threads, probe_w, probe_h, probe_c);
    if (!res.ok()) {
        if (err_out != nullptr) {
            *err_out = res.error;
        }
        return false;
    }
    return true;
}

Result<void> NcnnSession::run_float_into_result(const char* input_name,
                                                const float* input_data,
                                                const std::vector<int64_t>& input_shape,
                                                const char* output_name,
                                                std::vector<float>& out_buf,
                                                std::vector<int64_t>& out_shape,
                                                double* elapsed_ms_out) const {
    if (elapsed_ms_out != nullptr) {
        *elapsed_ms_out = 0.0;
    }
    if (input_data == nullptr) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn input_data is null");
    }

    int in_c = 0;
    int in_h = 0;
    int in_w = 0;
    if (input_shape.size() == 4u && input_shape[0] == 1 &&
        input_shape[1] > 0 && input_shape[2] > 0 && input_shape[3] > 0 &&
        input_shape[1] <= 64 && input_shape[2] <= kMaxSpatialDim && input_shape[3] <= kMaxSpatialDim) {
        in_c = static_cast<int>(input_shape[1]);
        in_h = static_cast<int>(input_shape[2]);
        in_w = static_cast<int>(input_shape[3]);
    } else if (input_shape.size() == 3u &&
               input_shape[0] > 0 && input_shape[1] > 0 && input_shape[2] > 0 &&
               input_shape[0] <= 64 && input_shape[1] <= kMaxSpatialDim && input_shape[2] <= kMaxSpatialDim) {
        in_c = static_cast<int>(input_shape[0]);
        in_h = static_cast<int>(input_shape[1]);
        in_w = static_cast<int>(input_shape[2]);
    } else {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn expects [1, C, H, W] or [C, H, W] input");
    }

    OutcomeHook hook = nullptr;
    void* hook_ctx = nullptr;
    double elapsed_ms = 0.0;
    Result<void> run_res = Result<void>::failure(ErrorCode::ModelLoadFailed, "ncnn session not loaded");

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!loaded_flag_.load(std::memory_order_acquire) || !impl_ || impl_->net == nullptr || impl_->api == nullptr) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "ncnn session not loaded");
        }
        hook = outcome_hook_;
        hook_ctx = outcome_ctx_;

        std::string resolved_in_name;
        int resolved_in_idx = -1;
        resolve_blob_target(input_name, impl_->input_names, impl_->input_indexes, resolved_in_name, resolved_in_idx);

        std::string resolved_out_name;
        int resolved_out_idx = -1;
        resolve_blob_target(output_name, impl_->output_names, impl_->output_indexes, resolved_out_name, resolved_out_idx);

        const std::string op_tag = common::normalize_op_tag(impl_->model_name, "ncnn_infer");
        common::ScopedOpSpan op_span(common::OpCategory::Inference, op_tag);
        op_span.set_inference_meta("NCNN", /*cold=*/false);

        const auto t0 = std::chrono::steady_clock::now();
        {
            // 推理期临时将线程绑定至手机中核簇（避开 Prime 超大核发热与小核 411ms 长尾），与 OrtSession 对齐。
            const ScopedCpuAffinity infer_affinity;
            run_res = run_ncnn_net_once(*impl_->api, impl_->net,
                                        resolved_in_name, resolved_in_idx,
                                        resolved_out_name, resolved_out_idx,
                                        input_data, in_w, in_h, in_c,
                                        out_buf, out_shape, /*max_out_elements=*/0u);
        }
        elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!run_res.ok()) {
            op_span.mark_error();
        }
        ModelMetricsRegistry::instance().record(impl_->model_name, elapsed_ms, run_res.ok());
    }

    if (elapsed_ms_out != nullptr) {
        *elapsed_ms_out = elapsed_ms;
    }
    if (hook != nullptr) {
        hook(hook_ctx, run_res.ok(), elapsed_ms);
    }
    return run_res;
}

Result<void> NcnnSession::run_float_multi_into_result(const char* input_name,
                                                      const float* input_data,
                                                      const std::vector<int64_t>& input_shape,
                                                      const MultiOutputTarget* outputs,
                                                      std::size_t output_count,
                                                      double* elapsed_ms_out) const {
    if (elapsed_ms_out != nullptr) {
        *elapsed_ms_out = 0.0;
    }
    if (input_data == nullptr || outputs == nullptr || output_count == 0u) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn multi-output arguments invalid");
    }

    int in_c = 0;
    int in_h = 0;
    int in_w = 0;
    if (input_shape.size() == 4u && input_shape[0] == 1 &&
        input_shape[1] > 0 && input_shape[2] > 0 && input_shape[3] > 0 &&
        input_shape[1] <= 64 && input_shape[2] <= kMaxSpatialDim && input_shape[3] <= kMaxSpatialDim) {
        in_c = static_cast<int>(input_shape[1]);
        in_h = static_cast<int>(input_shape[2]);
        in_w = static_cast<int>(input_shape[3]);
    } else if (input_shape.size() == 3u &&
               input_shape[0] > 0 && input_shape[1] > 0 && input_shape[2] > 0 &&
               input_shape[0] <= 64 && input_shape[1] <= kMaxSpatialDim && input_shape[2] <= kMaxSpatialDim) {
        in_c = static_cast<int>(input_shape[0]);
        in_h = static_cast<int>(input_shape[1]);
        in_w = static_cast<int>(input_shape[2]);
    } else {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "ncnn expects [1, C, H, W] or [C, H, W] input");
    }

    OutcomeHook hook = nullptr;
    void* hook_ctx = nullptr;
    double elapsed_ms = 0.0;
    Result<void> run_res = Result<void>::failure(ErrorCode::ModelLoadFailed, "ncnn session not loaded");

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!loaded_flag_.load(std::memory_order_acquire) || !impl_ || impl_->net == nullptr || impl_->api == nullptr) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "ncnn session not loaded");
        }
        hook = outcome_hook_;
        hook_ctx = outcome_ctx_;

        std::string resolved_in_name;
        int resolved_in_idx = -1;
        resolve_blob_target(input_name, impl_->input_names, impl_->input_indexes, resolved_in_name, resolved_in_idx);

        std::vector<std::pair<std::string, int>> resolved_outs(output_count);
        for (std::size_t i = 0; i < output_count; ++i) {
            resolve_blob_target(outputs[i].output_name,
                                impl_->output_names,
                                impl_->output_indexes,
                                resolved_outs[i].first,
                                resolved_outs[i].second,
                                outputs[i].fallback_index);
            if (resolved_outs[i].first.empty() && resolved_outs[i].second < 0) {
                return Result<void>::failure(ErrorCode::ModelShapeMismatch,
                                             "ncnn output target[" + std::to_string(i) + "] unresolved");
            }
        }

        const std::string op_tag = common::normalize_op_tag(impl_->model_name, "ncnn_infer");
        common::ScopedOpSpan op_span(common::OpCategory::Inference, op_tag);
        op_span.set_inference_meta("NCNN", /*cold=*/false);

        const auto t0 = std::chrono::steady_clock::now();
        {
            const ScopedCpuAffinity infer_affinity;
            run_res = run_ncnn_net_multi_once(*impl_->api, impl_->net,
                                              resolved_in_name, resolved_in_idx,
                                              resolved_outs,
                                              input_data, in_w, in_h, in_c,
                                              outputs, /*max_out_elements=*/0u);
        }
        elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!run_res.ok()) {
            op_span.mark_error();
        }
        ModelMetricsRegistry::instance().record(impl_->model_name, elapsed_ms, run_res.ok());
    }

    if (elapsed_ms_out != nullptr) {
        *elapsed_ms_out = elapsed_ms;
    }
    if (hook != nullptr) {
        hook(hook_ctx, run_res.ok(), elapsed_ms);
    }
    return run_res;
}

bool NcnnSession::run_float_into(const char* input_name,
                                 const float* input_data,
                                 const std::vector<int64_t>& input_shape,
                                 const char* output_name,
                                 std::vector<float>& out_buf,
                                 std::vector<int64_t>& out_shape,
                                 std::string* err_out,
                                 double* elapsed_ms_out) const {
    auto res = run_float_into_result(input_name, input_data, input_shape, output_name, out_buf, out_shape, elapsed_ms_out);
    if (!res.ok()) {
        if (err_out != nullptr) {
            *err_out = res.error;
        }
        return false;
    }
    return true;
}

} // namespace petit
