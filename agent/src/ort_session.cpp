#include "petit/ort_session.hpp"
#include "petit/model_metrics.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// 官方 onnxruntime_c_api.h 在 Windows 下用单下划线 `_stdcall` 定义 ORT_API_CALL，
// MinGW GCC 仅内置 `__stdcall`，此处在私有 .cpp 内做编译期映射，绝不污染头文件。
#if defined(__GNUC__) && !defined(_stdcall)
#define _stdcall __stdcall
#endif
#else
#include <dlfcn.h>
#endif

#include "onnxruntime_c_api.h"

namespace petit {

namespace {

static_assert(ORT_API_VERSION == 17, "onnxruntime_c_api.h must target ORT_API_VERSION 17");
constexpr std::uint32_t kTargetOrtApiVersion = 17u;

using OrtGetApiBaseFn = const ::OrtApiBase*(ORT_API_CALL*)();

// 防止进程退出阶段静态存储期 OrtSession 晚于 OrtRuntime 析构时触碰已销毁的 OrtEnv。
std::atomic<bool> g_ort_runtime_alive{false};

void set_error(std::string* err_out, const std::string& msg) {
    if (err_out != nullptr) {
        *err_out = msg;
    }
}

bool consume_status(const ::OrtApi* api, ::OrtStatus* status, std::string* err_out) {
    if (status == nullptr) {
        return true;
    }
    if (err_out != nullptr && api != nullptr) {
        const char* raw = api->GetErrorMessage(status);
        *err_out = (raw != nullptr && raw[0] != '\0') ? std::string(raw) : std::string("unknown ORT error");
    }
    if (api != nullptr) {
        api->ReleaseStatus(status);
    }
    return false;
}

template <typename T, auto ReleaseMember>
class OrtHandleGuard {
public:
    OrtHandleGuard(const ::OrtApi* api, T* ptr = nullptr) noexcept : api_(api), ptr_(ptr) {}
    ~OrtHandleGuard() { reset(); }

    OrtHandleGuard(const OrtHandleGuard&) = delete;
    OrtHandleGuard& operator=(const OrtHandleGuard&) = delete;

    T* get() const noexcept { return ptr_; }
    T** out_ptr() noexcept {
        reset();
        return &ptr_;
    }

    T* release() noexcept {
        T* p = ptr_;
        ptr_ = nullptr;
        return p;
    }

    void reset(T* next = nullptr) noexcept {
        if (ptr_ != nullptr && api_ != nullptr && (api_->*ReleaseMember) != nullptr) {
            (api_->*ReleaseMember)(ptr_);
        }
        ptr_ = next;
    }

private:
    const ::OrtApi* api_ = nullptr;
    T* ptr_ = nullptr;
};

using SessionOptionsGuard = OrtHandleGuard<::OrtSessionOptions, &::OrtApi::ReleaseSessionOptions>;
using SessionGuard = OrtHandleGuard<::OrtSession, &::OrtApi::ReleaseSession>;
using ValueGuard = OrtHandleGuard<::OrtValue, &::OrtApi::ReleaseValue>;
using TypeInfoGuard = OrtHandleGuard<::OrtTypeInfo, &::OrtApi::ReleaseTypeInfo>;
using TensorInfoGuard = OrtHandleGuard<::OrtTensorTypeAndShapeInfo, &::OrtApi::ReleaseTensorTypeAndShapeInfo>;

#ifdef _WIN32
std::string format_win32_error(DWORD code) {
    return "Win32 error " + std::to_string(static_cast<unsigned long>(code));
}

std::string narrow_utf8_lossy(const wchar_t* ws) {
    if (ws == nullptr || ws[0] == L'\0') {
        return {};
    }
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

bool load_ort_symbol_windows(void*& out_handle,
                             bool& out_owns_handle,
                             OrtGetApiBaseFn& out_fn,
                             std::string& out_error) {
    out_handle = nullptr;
    out_owns_handle = false;
    out_fn = nullptr;

    auto resolve_sym = [&](HMODULE mod, bool owns, const std::string& label) -> bool {
        if (mod == nullptr) {
            return false;
        }
        const FARPROC proc = ::GetProcAddress(mod, "OrtGetApiBase");
        if (proc == nullptr) {
            const DWORD err = ::GetLastError();
            if (owns) {
                ::FreeLibrary(mod);
            }
            out_error = "OrtGetApiBase symbol missing in " + label + " (" + format_win32_error(err) + ")";
            return false;
        }
        OrtGetApiBaseFn fn = nullptr;
        static_assert(sizeof(fn) == sizeof(proc), "function pointer size mismatch");
        std::memcpy(&fn, &proc, sizeof(fn));
        out_handle = static_cast<void*>(mod);
        out_owns_handle = owns;
        out_fn = fn;
        return true;
    };

    if (const wchar_t* env_lib = ::_wgetenv(L"PETIT_ORT_LIB"); env_lib != nullptr && env_lib[0] != L'\0') {
        // LOAD_WITH_ALTERED_SEARCH_PATH 使同目录下的 onnxruntime_providers_shared.dll 等伴随依赖可被解析。
        HMODULE mod = ::LoadLibraryExW(env_lib, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (mod == nullptr) {
            mod = ::LoadLibraryW(env_lib);
        }
        if (mod == nullptr) {
            out_error = "failed to load PETIT_ORT_LIB='" + narrow_utf8_lossy(env_lib) + "' (" +
                        format_win32_error(::GetLastError()) + ")";
            return false;
        }
        return resolve_sym(mod, /*owns=*/true, narrow_utf8_lossy(env_lib));
    }

    constexpr const wchar_t* kCandidates[] = {L"onnxruntime.dll", L"onnxruntime_maa.dll"};
    for (const wchar_t* name : kCandidates) {
        if (HMODULE existing = ::GetModuleHandleW(name); existing != nullptr) {
            if (resolve_sym(existing, /*owns=*/false, narrow_utf8_lossy(name))) {
                return true;
            }
        }
    }
    for (const wchar_t* name : kCandidates) {
        if (HMODULE loaded = ::LoadLibraryW(name); loaded != nullptr) {
            if (resolve_sym(loaded, /*owns=*/true, narrow_utf8_lossy(name))) {
                return true;
            }
        }
    }
    out_error = "onnxruntime.dll not found (set PETIT_ORT_LIB to specify path)";
    return false;
}
#else
bool load_ort_symbol_posix(void*& out_handle,
                           bool& out_owns_handle,
                           OrtGetApiBaseFn& out_fn,
                           std::string& out_error) {
    out_handle = nullptr;
    out_owns_handle = false;
    out_fn = nullptr;

    auto extract_fn = [](void* sym) -> OrtGetApiBaseFn {
        OrtGetApiBaseFn fn = nullptr;
        static_assert(sizeof(fn) == sizeof(sym), "function pointer size mismatch");
        std::memcpy(&fn, &sym, sizeof(fn));
        return fn;
    };

    if (const char* env_lib = std::getenv("PETIT_ORT_LIB"); env_lib != nullptr && env_lib[0] != '\0') {
        ::dlerror();
        void* handle = ::dlopen(env_lib, RTLD_LAZY | RTLD_LOCAL);
        if (handle == nullptr) {
            const char* err = ::dlerror();
            out_error = std::string("failed to dlopen PETIT_ORT_LIB='") + env_lib + "': " +
                        (err != nullptr ? err : "unknown error");
            return false;
        }
        ::dlerror();
        void* sym = ::dlsym(handle, "OrtGetApiBase");
        if (sym == nullptr) {
            const char* err = ::dlerror();
            ::dlclose(handle);
            out_error = std::string("OrtGetApiBase missing in PETIT_ORT_LIB: ") +
                        (err != nullptr ? err : "symbol not found");
            return false;
        }
        out_handle = handle;
        out_owns_handle = true;
        out_fn = extract_fn(sym);
        return true;
    }

    // 优先检索当前进程全局符号表：若 MaaFramework 已载入 libonnxruntime.so，零额外加载。
    if (void* self_handle = ::dlopen(nullptr, RTLD_NOW); self_handle != nullptr) {
        ::dlerror();
        void* sym = ::dlsym(self_handle, "OrtGetApiBase");
        ::dlclose(self_handle);
        if (sym != nullptr) {
            out_handle = nullptr;
            out_owns_handle = false;
            out_fn = extract_fn(sym);
            return true;
        }
    }

#ifdef __APPLE__
    constexpr const char* kCandidates[] = {"libonnxruntime.dylib", "libonnxruntime.so"};
#else
    constexpr const char* kCandidates[] = {"libonnxruntime.so"};
#endif
    for (const char* name : kCandidates) {
        ::dlerror();
        void* handle = ::dlopen(name, RTLD_LAZY | RTLD_LOCAL);
        if (handle == nullptr) {
            const char* err = ::dlerror();
            out_error = std::string("dlopen(") + name + ") failed: " + (err != nullptr ? err : "not found");
            continue;
        }
        ::dlerror();
        void* sym = ::dlsym(handle, "OrtGetApiBase");
        if (sym == nullptr) {
            const char* err = ::dlerror();
            ::dlclose(handle);
            out_error = std::string("OrtGetApiBase missing in ") + name + ": " +
                        (err != nullptr ? err : "symbol not found");
            continue;
        }
        out_handle = handle;
        out_owns_handle = true;
        out_fn = extract_fn(sym);
        return true;
    }
    return false;
}
#endif

void close_unused_lib_handle(void* handle, bool owns_handle) noexcept {
    if (!owns_handle || handle == nullptr) {
        return;
    }
#ifdef _WIN32
    ::FreeLibrary(static_cast<HMODULE>(handle));
#else
    ::dlclose(handle);
#endif
}

} // namespace

struct OrtRuntime::Impl {
    void* lib_handle = nullptr;
    bool owns_lib = false;
    const ::OrtApi* api = nullptr;
    ::OrtEnv* env = nullptr;
    ::OrtMemoryInfo* cpu_mem_info = nullptr;
    std::uint32_t api_version = 0;
    std::string version_string;
    std::string last_error;
    bool available = false;
};

OrtRuntime& OrtRuntime::instance() {
    static OrtRuntime runtime;
    return runtime;
}

OrtRuntime::OrtRuntime() : impl_(std::make_unique<Impl>()) {
    OrtGetApiBaseFn get_api_base = nullptr;
#ifdef _WIN32
    const bool loaded = load_ort_symbol_windows(impl_->lib_handle, impl_->owns_lib, get_api_base, impl_->last_error);
#else
    const bool loaded = load_ort_symbol_posix(impl_->lib_handle, impl_->owns_lib, get_api_base, impl_->last_error);
#endif
    if (!loaded || get_api_base == nullptr) {
        return;
    }

    const ::OrtApiBase* base = get_api_base();
    if (base == nullptr) {
        impl_->last_error = "OrtGetApiBase returned nullptr";
        close_unused_lib_handle(impl_->lib_handle, impl_->owns_lib);
        impl_->lib_handle = nullptr;
        return;
    }
    if (base->GetVersionString != nullptr) {
        const char* ver = base->GetVersionString();
        if (ver != nullptr) {
            impl_->version_string = ver;
        }
    }

    // 固定请求 ORT API v17，兼容 1.17 .. 1.32+（含 Android 1.22.0 与本机 1.32.0）。
    const ::OrtApi* api = (base->GetApi != nullptr) ? base->GetApi(kTargetOrtApiVersion) : nullptr;
    if (api == nullptr) {
        impl_->last_error = "OrtApiBase::GetApi(17) returned nullptr (runtime version='" +
                            impl_->version_string + "')";
        close_unused_lib_handle(impl_->lib_handle, impl_->owns_lib);
        impl_->lib_handle = nullptr;
        return;
    }

    ::OrtEnv* env = nullptr;
    if (!consume_status(api, api->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "petit_agent", &env), &impl_->last_error)) {
        close_unused_lib_handle(impl_->lib_handle, impl_->owns_lib);
        impl_->lib_handle = nullptr;
        return;
    }

    ::OrtMemoryInfo* mem_info = nullptr;
    if (!consume_status(api, api->CreateCpuMemoryInfo(OrtArenaAllocator, OrtMemTypeDefault, &mem_info),
                        &impl_->last_error)) {
        api->ReleaseEnv(env);
        close_unused_lib_handle(impl_->lib_handle, impl_->owns_lib);
        impl_->lib_handle = nullptr;
        return;
    }

    impl_->api = api;
    impl_->env = env;
    impl_->cpu_mem_info = mem_info;
    impl_->api_version = kTargetOrtApiVersion;
    impl_->available = true;
    impl_->last_error.clear();
    g_ort_runtime_alive.store(true, std::memory_order_release);
}

OrtRuntime::~OrtRuntime() {
    g_ort_runtime_alive.store(false, std::memory_order_release);
    if (!impl_ || impl_->api == nullptr) {
        return;
    }
    if (impl_->cpu_mem_info != nullptr) {
        impl_->api->ReleaseMemoryInfo(impl_->cpu_mem_info);
        impl_->cpu_mem_info = nullptr;
    }
    if (impl_->env != nullptr) {
        impl_->api->ReleaseEnv(impl_->env);
        impl_->env = nullptr;
    }
    // 进程退出期不调用 FreeLibrary/dlclose 卸载已激活的 ORT 共享库，
    // 避免 Windows loader lock 或 ORT 内部线程池析构发生死锁。
    impl_->available = false;
}

bool OrtRuntime::available() const noexcept {
    return impl_ && impl_->available;
}

std::uint32_t OrtRuntime::api_version() const noexcept {
    return impl_ ? impl_->api_version : 0u;
}

const std::string& OrtRuntime::version_string() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->version_string : kEmpty;
}

const std::string& OrtRuntime::last_error() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->last_error : kEmpty;
}

struct OrtSession::Impl {
    const ::OrtApi* api = nullptr;
    ::OrtSession* session = nullptr;
    bool xnnpack_enabled = false;
    bool allow_spinning_disabled = false;
    int intra_threads = 0;
    std::string model_name;

    void release() noexcept {
        if (session != nullptr && api != nullptr && g_ort_runtime_alive.load(std::memory_order_acquire)) {
            api->ReleaseSession(session);
        }
        session = nullptr;
        api = nullptr;
        xnnpack_enabled = false;
        allow_spinning_disabled = false;
        intra_threads = 0;
        model_name.clear();
    }

    ~Impl() { release(); }
};

OrtSession::OrtSession() = default;

OrtSession::~OrtSession() {
    reset();
}

OrtSession::OrtSession(OrtSession&& other) noexcept {
    std::lock_guard<std::mutex> lock(other.mutex_);
    impl_ = std::move(other.impl_);
}

OrtSession& OrtSession::operator=(OrtSession&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    std::scoped_lock lock(mutex_, other.mutex_);
    if (impl_) {
        impl_->release();
    }
    impl_ = std::move(other.impl_);
    return *this;
}

void OrtSession::reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_) {
        impl_->release();
    }
}

bool OrtSession::loaded() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_ && impl_->session != nullptr;
}

namespace {
std::atomic<bool> g_ort_allow_spinning_disabled{false};
} // namespace

bool ort_allow_spinning_disabled() noexcept {
    return g_ort_allow_spinning_disabled.load(std::memory_order_acquire);
}

void set_ort_allow_spinning_disabled_for_test(bool disabled) noexcept {
    g_ort_allow_spinning_disabled.store(disabled, std::memory_order_release);
}

bool OrtSession::using_xnnpack() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_ && impl_->session != nullptr && impl_->xnnpack_enabled;
}

bool OrtSession::allow_spinning_disabled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_ && impl_->session != nullptr && impl_->allow_spinning_disabled;
}

int OrtSession::intra_threads() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return (impl_ && impl_->session != nullptr) ? impl_->intra_threads : 0;
}

std::vector<int64_t> OrtSession::input_shape(std::size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) {
        return {};
    }
    const ::OrtApi* api = impl_->api;
    if (api->SessionGetInputTypeInfo == nullptr || api->CastTypeInfoToTensorInfo == nullptr ||
        api->GetDimensionsCount == nullptr || api->GetDimensions == nullptr) {
        return {};
    }
    TypeInfoGuard type_info(api);
    if (!consume_status(api, api->SessionGetInputTypeInfo(impl_->session, index, type_info.out_ptr()), nullptr) ||
        type_info.get() == nullptr) {
        return {};
    }
    const ::OrtTensorTypeAndShapeInfo* tensor_info = nullptr;
    if (!consume_status(api, api->CastTypeInfoToTensorInfo(type_info.get(), &tensor_info), nullptr) ||
        tensor_info == nullptr) {
        return {};
    }
    std::size_t dim_count = 0;
    if (!consume_status(api, api->GetDimensionsCount(tensor_info, &dim_count), nullptr) || dim_count == 0u) {
        return {};
    }
    std::vector<int64_t> dims(dim_count, -1);
    if (!consume_status(api, api->GetDimensions(tensor_info, dims.data(), dim_count), nullptr)) {
        return {};
    }
    return dims;
}

std::string OrtSession::input_name(std::size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) {
        return {};
    }
    const ::OrtApi* api = impl_->api;
    if (api->GetAllocatorWithDefaultOptions == nullptr || api->SessionGetInputName == nullptr ||
        api->AllocatorFree == nullptr) {
        return {};
    }
    ::OrtAllocator* allocator = nullptr;
    if (!consume_status(api, api->GetAllocatorWithDefaultOptions(&allocator), nullptr) || allocator == nullptr) {
        return {};
    }
    char* raw_name = nullptr;
    if (!consume_status(api, api->SessionGetInputName(impl_->session, index, allocator, &raw_name), nullptr) ||
        raw_name == nullptr) {
        return {};
    }
    std::string name(raw_name);
    (void)consume_status(api, api->AllocatorFree(allocator, raw_name), nullptr);
    return name;
}

bool OrtSession::load(const std::filesystem::path& model_path,
                      int intra_threads,
                      std::string* err_out) {
    if (err_out != nullptr) {
        err_out->clear();
    }
    reset();

    if (model_path.empty()) {
        set_error(err_out, "empty model path");
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(model_path, ec) || ec) {
        const auto u8name = model_path.filename().u8string();
        set_error(err_out, "model file not found: " + std::string(u8name.begin(), u8name.end()));
        return false;
    }

    OrtRuntime& runtime = OrtRuntime::instance();
    if (!runtime.available() || !runtime.impl_ || runtime.impl_->api == nullptr || runtime.impl_->env == nullptr) {
        set_error(err_out, runtime.last_error().empty() ? "ONNX Runtime unavailable" : runtime.last_error());
        return false;
    }

    const ::OrtApi* api = runtime.impl_->api;
    SessionOptionsGuard opts(api);
    if (!consume_status(api, api->CreateSessionOptions(opts.out_ptr()), err_out)) {
        return false;
    }

    const int threads = std::max(1, intra_threads);
    // 禁用 ORT 忙等线程自旋并记录真实生效状态（intra/inter 两项均成功才记为 true，不再在 ACK 中硬编码）。
    bool intra_spin_disabled = false;
    bool inter_spin_disabled = false;
    if (api->AddSessionConfigEntry != nullptr) {
        if (::OrtStatus* st = api->AddSessionConfigEntry(opts.get(), "session.intra_op.allow_spinning", "0");
            st != nullptr) {
            api->ReleaseStatus(st);
        } else {
            intra_spin_disabled = true;
        }
        if (::OrtStatus* st = api->AddSessionConfigEntry(opts.get(), "session.inter_op.allow_spinning", "0");
            st != nullptr) {
            api->ReleaseStatus(st);
        } else {
            inter_spin_disabled = true;
        }
    }
    const bool spin_disabled = intra_spin_disabled && inter_spin_disabled;

    bool xnnpack_attached = false;
    const char* disable_xnnpack_env = std::getenv("PETIT_ORT_DISABLE_XNNPACK");
    const bool allow_xnnpack = (disable_xnnpack_env == nullptr || std::strcmp(disable_xnnpack_env, "1") != 0);
    if (allow_xnnpack && api->SessionOptionsAppendExecutionProvider != nullptr) {
        const std::string thread_str = std::to_string(threads);
        const char* ep_keys[1] = {"intra_op_num_threads"};
        const char* ep_vals[1] = {thread_str.c_str()};
        ::OrtStatus* ep_status =
            api->SessionOptionsAppendExecutionProvider(opts.get(), "XNNPACK", ep_keys, ep_vals, 1u);
        if (ep_status == nullptr) {
            xnnpack_attached = true;
        } else {
            api->ReleaseStatus(ep_status);
        }
    }

    // When XNNPACK manages its own worker pool, keep ORT default intra-op pool at 1 thread
    // so two separate thread pools never compete across mobile big.LITTLE cores.
    const int ort_intra_threads = xnnpack_attached ? 1 : threads;
    if (!consume_status(api, api->SetIntraOpNumThreads(opts.get(), ort_intra_threads), err_out) ||
        !consume_status(api, api->SetInterOpNumThreads(opts.get(), 1), err_out) ||
        !consume_status(api, api->SetSessionExecutionMode(opts.get(), ORT_SEQUENTIAL), err_out) ||
        !consume_status(api, api->SetSessionGraphOptimizationLevel(opts.get(), ORT_ENABLE_ALL), err_out)) {
        return false;
    }

    SessionGuard new_session(api);
#ifdef _WIN32
    // Windows 下使用 UTF-16 宽字符路径，避免中文目录路径导致 CreateSession 失败。
    const std::wstring wpath = model_path.wstring();
    const bool created = consume_status(
        api, api->CreateSession(runtime.impl_->env, wpath.c_str(), opts.get(), new_session.out_ptr()), err_out);
#else
    const std::string upath = model_path.string();
    const bool created = consume_status(
        api, api->CreateSession(runtime.impl_->env, upath.c_str(), opts.get(), new_session.out_ptr()), err_out);
#endif
    if (!created || new_session.get() == nullptr) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_) {
        impl_ = std::make_unique<Impl>();
    }
    impl_->release();
    impl_->api = api;
    impl_->session = new_session.release();
    impl_->xnnpack_enabled = xnnpack_attached;
    impl_->allow_spinning_disabled = spin_disabled;
    impl_->intra_threads = threads;
    g_ort_allow_spinning_disabled.store(spin_disabled, std::memory_order_release);
    {
        const auto u8stem = model_path.stem().u8string();
        std::string stem(u8stem.begin(), u8stem.end());
        const auto parent_u8 = model_path.parent_path().filename().u8string();
        std::string parent(parent_u8.begin(), parent_u8.end());
        if (!parent.empty() && parent != "model" && parent != "models" && parent != "." && parent != "..") {
            impl_->model_name = parent + "/" + stem;
        } else {
            impl_->model_name = stem.empty() ? "ort_model" : stem;
        }
    }
    return true;
}

bool OrtSession::run_float(const char* input_name,
                           const float* input_data,
                           const std::vector<int64_t>& input_shape,
                           const char* output_name,
                           std::vector<float>& out_data,
                           std::vector<int64_t>& out_shape,
                           std::string* err_out) const {
    if (err_out != nullptr) {
        err_out->clear();
    }
    out_data.clear();
    out_shape.clear();

    if (input_name == nullptr || input_name[0] == '\0' || output_name == nullptr || output_name[0] == '\0') {
        set_error(err_out, "input_name or output_name is empty");
        return false;
    }
    if (input_data == nullptr || input_shape.empty()) {
        set_error(err_out, "input_data or input_shape is empty");
        return false;
    }

    std::size_t elem_count = 1;
    for (int64_t dim : input_shape) {
        if (dim <= 0) {
            set_error(err_out, "input_shape contains non-positive dimension");
            return false;
        }
        const auto udim = static_cast<std::size_t>(dim);
        if (elem_count > std::numeric_limits<std::size_t>::max() / udim) {
            set_error(err_out, "input_shape element count overflow");
            return false;
        }
        elem_count *= udim;
    }
    if (elem_count > std::numeric_limits<std::size_t>::max() / sizeof(float)) {
        set_error(err_out, "input byte size overflow");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) {
        set_error(err_out, "OrtSession is not loaded");
        return false;
    }

    OrtRuntime& runtime = OrtRuntime::instance();
    if (!runtime.available() || !runtime.impl_ || runtime.impl_->cpu_mem_info == nullptr) {
        set_error(err_out, "ONNX Runtime unavailable");
        return false;
    }

    const ::OrtApi* api = impl_->api;
    ValueGuard input_val(api);
    if (!consume_status(
            api,
            api->CreateTensorWithDataAsOrtValue(runtime.impl_->cpu_mem_info,
                                                 const_cast<float*>(input_data),
                                                 elem_count * sizeof(float),
                                                 input_shape.data(),
                                                 input_shape.size(),
                                                 ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
                                                 input_val.out_ptr()),
            err_out)) {
        return false;
    }

    const char* input_names[1] = {input_name};
    const char* output_names[1] = {output_name};
    const ::OrtValue* input_values[1] = {input_val.get()};
    ::OrtValue* raw_outputs[1] = {nullptr};

    const auto t0 = std::chrono::steady_clock::now();
    const bool run_ok = consume_status(
        api,
        api->Run(impl_->session, nullptr, input_names, input_values, 1u, output_names, 1u, raw_outputs),
        err_out);
    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    ModelMetricsRegistry::instance().record(impl_->model_name, elapsed_ms, run_ok && raw_outputs[0] != nullptr);
    ValueGuard output_val(api, raw_outputs[0]);
    if (!run_ok || output_val.get() == nullptr) {
        return false;
    }

    int is_tensor = 0;
    if (!consume_status(api, api->IsTensor(output_val.get(), &is_tensor), err_out) || is_tensor == 0) {
        if (err_out != nullptr && err_out->empty()) {
            *err_out = "ORT output is not a tensor";
        }
        return false;
    }

    TensorInfoGuard shape_info(api);
    if (!consume_status(api, api->GetTensorTypeAndShape(output_val.get(), shape_info.out_ptr()), err_out) ||
        shape_info.get() == nullptr) {
        return false;
    }

    ONNXTensorElementDataType elem_type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    if (!consume_status(api, api->GetTensorElementType(shape_info.get(), &elem_type), err_out)) {
        return false;
    }
    if (elem_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        set_error(err_out, "ORT output tensor element type is not float32");
        return false;
    }

    std::size_t dim_count = 0;
    if (!consume_status(api, api->GetDimensionsCount(shape_info.get(), &dim_count), err_out)) {
        return false;
    }
    out_shape.resize(dim_count);
    if (dim_count > 0 &&
        !consume_status(api, api->GetDimensions(shape_info.get(), out_shape.data(), dim_count), err_out)) {
        out_shape.clear();
        return false;
    }

    std::size_t out_elem_count = 0;
    if (!consume_status(api, api->GetTensorShapeElementCount(shape_info.get(), &out_elem_count), err_out)) {
        out_shape.clear();
        return false;
    }

    if (out_elem_count > 0) {
        void* raw_data = nullptr;
        if (!consume_status(api, api->GetTensorMutableData(output_val.get(), &raw_data), err_out) ||
            raw_data == nullptr) {
            if (err_out != nullptr && err_out->empty()) {
                *err_out = "ORT output tensor data pointer is null";
            }
            out_shape.clear();
            return false;
        }
        const auto* float_ptr = static_cast<const float*>(raw_data);
        out_data.assign(float_ptr, float_ptr + out_elem_count);
    }
    return true;
}

namespace {

std::string_view trim_ascii(std::string_view text) noexcept {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    return text;
}

std::optional<int> parse_decimal_uint_bounded(std::string_view text, int max_val) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    int value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        const int digit = ch - '0';
        if (value > (max_val - digit) / 10) {
            return std::nullopt;
        }
        value = value * 10 + digit;
    }
    return value;
}

std::optional<std::string> read_small_text_file(const std::filesystem::path& path) noexcept {
    try {
        std::error_code ec;
        if (path.empty() || !std::filesystem::is_regular_file(path, ec) || ec) {
            return std::nullopt;
        }
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs.is_open()) {
            return std::nullopt;
        }
        char buf[1024] = {};
        ifs.read(buf, sizeof(buf));
        const std::streamsize n = ifs.gcount();
        if (n <= 0) {
            return std::nullopt;
        }
        return std::string(buf, static_cast<std::size_t>(n));
    } catch (...) {
        return std::nullopt;
    }
}

bool is_cpu_index_dir_name(std::string_view name) noexcept {
    if (name.size() <= 3u || name.substr(0, 3) != "cpu") {
        return false;
    }
    for (std::size_t i = 3u; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    return true;
}

} // namespace

ModelPrecision parse_model_precision(std::string_view text) noexcept {
    const std::string_view trimmed = trim_ascii(text);
    if (trimmed.empty()) {
        return ModelPrecision::Auto;
    }
    std::string lower;
    lower.reserve(trimmed.size());
    for (char ch : trimmed) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (lower == "fp32") {
        return ModelPrecision::Fp32;
    }
    if (lower == "fp16") {
        return ModelPrecision::Fp16;
    }
    if (lower == "int8") {
        return ModelPrecision::Int8;
    }
    return ModelPrecision::Auto;
}

const char* model_precision_to_string(ModelPrecision precision) noexcept {
    switch (precision) {
    case ModelPrecision::Fp32: return "fp32";
    case ModelPrecision::Fp16: return "fp16";
    case ModelPrecision::Int8: return "int8";
    case ModelPrecision::Auto:
    default: return "auto";
    }
}

std::optional<int> parse_cpu_range_list(std::string_view text) noexcept {
    constexpr int kMaxSupportedCpuIndex = 255;
    const std::string_view trimmed = trim_ascii(text);
    if (trimmed.empty()) {
        return std::nullopt;
    }

    std::bitset<256> seen{};
    std::size_t pos = 0;
    while (pos <= trimmed.size()) {
        const std::size_t comma = trimmed.find(',', pos);
        const std::string_view token = trim_ascii(
            (comma == std::string_view::npos) ? trimmed.substr(pos) : trimmed.substr(pos, comma - pos));
        if (token.empty()) {
            return std::nullopt;
        }

        const std::size_t dash = token.find('-');
        if (dash == std::string_view::npos) {
            const auto cpu = parse_decimal_uint_bounded(token, kMaxSupportedCpuIndex);
            if (!cpu.has_value()) {
                return std::nullopt;
            }
            seen.set(static_cast<std::size_t>(*cpu));
        } else {
            if (token.find('-', dash + 1u) != std::string_view::npos) {
                return std::nullopt;
            }
            const auto start = parse_decimal_uint_bounded(trim_ascii(token.substr(0, dash)), kMaxSupportedCpuIndex);
            const auto end = parse_decimal_uint_bounded(trim_ascii(token.substr(dash + 1u)), kMaxSupportedCpuIndex);
            if (!start.has_value() || !end.has_value() || *start > *end) {
                return std::nullopt;
            }
            for (int i = *start; i <= *end; ++i) {
                seen.set(static_cast<std::size_t>(i));
            }
        }

        if (comma == std::string_view::npos) {
            break;
        }
        pos = comma + 1u;
    }

    const std::size_t count = seen.count();
    if (count == 0u || count > 256u) {
        return std::nullopt;
    }
    return static_cast<int>(count);
}

int probe_real_cpu_cores_from_dir(const std::filesystem::path& sys_cpu_dir,
                                  unsigned int fallback_hw_concurrency) noexcept {
    if (!sys_cpu_dir.empty()) {
        if (const auto possible = read_small_text_file(sys_cpu_dir / "possible"); possible.has_value()) {
            if (const auto parsed = parse_cpu_range_list(*possible); parsed.has_value()) {
                return *parsed;
            }
        }
        if (const auto present = read_small_text_file(sys_cpu_dir / "present"); present.has_value()) {
            if (const auto parsed = parse_cpu_range_list(*present); parsed.has_value()) {
                return *parsed;
            }
        }
        try {
            std::error_code ec;
            if (std::filesystem::is_directory(sys_cpu_dir, ec) && !ec) {
                int cpu_dirs = 0;
                for (const auto& entry : std::filesystem::directory_iterator(sys_cpu_dir, ec)) {
                    if (ec) {
                        break;
                    }
                    std::error_code dir_ec;
                    if (!entry.is_directory(dir_ec) || dir_ec) {
                        continue;
                    }
                    const std::string name = entry.path().filename().string();
                    if (is_cpu_index_dir_name(name)) {
                        ++cpu_dirs;
                        if (cpu_dirs > 256) {
                            cpu_dirs = 0;
                            break;
                        }
                    }
                }
                if (cpu_dirs >= 1 && cpu_dirs <= 256) {
                    return cpu_dirs;
                }
            }
        } catch (...) {
            // 权限受限时安全跳过目录枚举，走 hardware_concurrency() 回退。
        }
    }

    const unsigned int hw =
        (fallback_hw_concurrency > 0u) ? fallback_hw_concurrency : std::thread::hardware_concurrency();
    return static_cast<int>(std::max(1u, hw));
}

int probe_real_cpu_cores() noexcept {
#ifdef _WIN32
    return static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
#else
    return probe_real_cpu_cores_from_dir(std::filesystem::path("/sys/devices/system/cpu"),
                                         std::thread::hardware_concurrency());
#endif
}

int compute_ort_hard_cap(int real_cores) noexcept {
    const int safe_cores = std::max(1, real_cores);
    return static_cast<int>(std::max<std::int64_t>(1, (static_cast<std::int64_t>(safe_cores) * 50) / 100));
}

InferenceConfig InferenceConfig::from_cores(int real_cores, int configured) noexcept {
    InferenceConfig cfg{};
    cfg.real_cpu_cores = std::max(1, real_cores);
    cfg.hard_cap_threads = compute_ort_hard_cap(cfg.real_cpu_cores);
    cfg.configured_threads = (configured > 0) ? configured : 0;
    return cfg;
}

InferenceConfig InferenceConfig::from_env(int real_cores_override) noexcept {
    const int real_cores = (real_cores_override > 0) ? real_cores_override : probe_real_cpu_cores();
    int configured = 0;
    if (const char* env_threads = std::getenv("PETIT_ORT_THREADS"); env_threads != nullptr && env_threads[0] != '\0') {
        const std::string_view trimmed = trim_ascii(env_threads);
        if (const auto parsed = parse_decimal_uint_bounded(trimmed, 1024); parsed.has_value()) {
            configured = *parsed;
        } else if (!trimmed.empty() && trimmed.front() >= '0' && trimmed.front() <= '9') {
            // 全为数字但超出 1024 上界时视作超大请求值，交由 effective_budget() 钳位至 hard_cap。
            bool all_digits = true;
            for (char ch : trimmed) {
                if (ch < '0' || ch > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                configured = 1024;
            }
        }
    }
    return InferenceConfig::from_cores(real_cores, configured);
}

} // namespace petit
