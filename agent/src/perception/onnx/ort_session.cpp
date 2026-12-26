#include "petit/ort_session.hpp"

#include <algorithm>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <system_error>
#include <thread>
#include <utility>

#include "ort_cache.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/cpu_affinity.hpp"
#include "petit/model_metrics.hpp"
#include "petit/perception/onnx/model_probe.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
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
static_assert(perception::onnx::ort_graph_opt_level_for_mode(
                  perception::onnx::OrtCacheLoadMode::LoadPreOptimizedCache) == static_cast<int>(ORT_DISABLE_ALL),
              "LoadPreOptimizedCache must map strictly to ORT_DISABLE_ALL");
static_assert(perception::onnx::ort_graph_opt_level_for_mode(
                  perception::onnx::OrtCacheLoadMode::GenerateFromRawModel) == static_cast<int>(ORT_ENABLE_ALL),
              "GenerateFromRawModel must map strictly to ORT_ENABLE_ALL");
constexpr std::uint32_t kTargetOrtApiVersion = 17u;

using OrtGetApiBaseFn = const ::OrtApiBase*(ORT_API_CALL*)();

// 防止进程退出阶段静态存储期 OrtSession 晚于 OrtRuntime 析构时触碰已销毁的 OrtEnv。
std::atomic<bool> g_ort_runtime_alive{false};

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
            if (owns) ::FreeLibrary(mod);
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
        HMODULE mod = ::LoadLibraryExW(env_lib, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (mod == nullptr) mod = ::LoadLibraryW(env_lib);
        if (mod == nullptr) {
            out_error = "failed to load PETIT_ORT_LIB='" + narrow_utf8_lossy(env_lib) + "' (" +
                        format_win32_error(::GetLastError()) + ")";
            return false;
        }
        return resolve_sym(mod, true, narrow_utf8_lossy(env_lib));
    }

    constexpr const wchar_t* kCandidates[] = {L"onnxruntime.dll", L"onnxruntime_maa.dll"};
    for (const wchar_t* name : kCandidates) {
        if (HMODULE existing = ::GetModuleHandleW(name); existing != nullptr) {
            if (resolve_sym(existing, false, narrow_utf8_lossy(name))) return true;
        }
    }
    for (const wchar_t* name : kCandidates) {
        if (HMODULE loaded = ::LoadLibraryW(name); loaded != nullptr) {
            if (resolve_sym(loaded, true, narrow_utf8_lossy(name))) return true;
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

    auto extract_base = [](void* sym) -> OrtGetApiBaseFn {
        OrtGetApiBaseFn fn = nullptr;
        static_assert(sizeof(fn) == sizeof(sym), "function pointer size mismatch");
        std::memcpy(&fn, &sym, sizeof(fn));
        return fn;
    };

    if (const auto env_lib = common::get_runtime_env("PETIT_ORT_LIB");
        env_lib.has_value() && !env_lib->empty()) {
        ::dlerror();
        void* handle = ::dlopen(env_lib->c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (handle == nullptr) {
            const char* err = ::dlerror();
            out_error = std::string("failed to dlopen PETIT_ORT_LIB='") + *env_lib + "': " +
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
        out_fn = extract_base(sym);
        return true;
    }

    // 优先检索当前进程全局符号表：若 MaaFramework 已载入 libonnxruntime.so，零额外加载。
    if (void* self_handle = ::dlopen(nullptr, RTLD_NOW); self_handle != nullptr) {
        ::dlerror();
        void* sym = ::dlsym(self_handle, "OrtGetApiBase");
        if (sym != nullptr) {
            ::dlclose(self_handle);
            out_handle = nullptr;
            out_owns_handle = false;
            out_fn = extract_base(sym);
            return true;
        }
        ::dlclose(self_handle);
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
        out_fn = extract_base(sym);
        return true;
    }
    return false;
}
#endif

void close_unused_lib_handle(void* handle, bool owns_handle) noexcept {
    if (!owns_handle || handle == nullptr) return;
#ifdef _WIN32
    ::FreeLibrary(static_cast<HMODULE>(handle));
#else
    ::dlclose(handle);
#endif
}

bool is_xnnpack_disabled_by_env() noexcept {
    // Android 下 XNNPACK 内部 pthreadpool 硬编码 10 万次忙等自旋，会绕过 allow_spinning=0
    // 并与前台 3D 游戏争抢大核引发热降频；默认走纯 CPU EP，仅在显式配置 PETIT_ORT_ENABLE_XNNPACK=1
    // 且未设置 PETIT_ORT_DISABLE_XNNPACK=1 时才开启实验性 XNNPACK 路径。
    if (const auto dis = common::get_runtime_env("PETIT_ORT_DISABLE_XNNPACK");
        dis.has_value() && *dis == "1") {
        return true;
    }
    const auto en = common::get_runtime_env("PETIT_ORT_ENABLE_XNNPACK");
    return !(en.has_value() && *en == "1");
}

std::optional<int> parse_decimal_uint_bounded(std::string_view text, int max_val) noexcept {
    if (text.empty()) return std::nullopt;
    int value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return std::nullopt;
        const int digit = ch - '0';
        if (value > (max_val - digit) / 10) return std::nullopt;
        value = value * 10 + digit;
    }
    return value;
}

std::optional<std::string> read_small_text_file(const std::filesystem::path& path) noexcept {
    std::error_code ec;
    if (path.empty() || !std::filesystem::is_regular_file(path, ec) || ec) {
        return std::nullopt;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    char buf[1024] = {};
    ifs.read(buf, sizeof(buf));
    const std::streamsize n = ifs.gcount();
    if (n <= 0) return std::nullopt;
    return std::string(buf, static_cast<std::size_t>(n));
}

bool is_cpu_index_dir_name(std::string_view name) noexcept {
    if (name.size() <= 3u || name.substr(0, 3) != "cpu") return false;
    for (std::size_t i = 3u; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    return true;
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
    const bool loaded = load_ort_symbol_windows(
        impl_->lib_handle, impl_->owns_lib, get_api_base, impl_->last_error);
#else
    const bool loaded = load_ort_symbol_posix(
        impl_->lib_handle, impl_->owns_lib, get_api_base, impl_->last_error);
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
        if (const char* ver = base->GetVersionString(); ver != nullptr) {
            impl_->version_string = ver;
        }
    }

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
    if (!impl_ || impl_->api == nullptr) return;
    if (impl_->cpu_mem_info != nullptr) {
        impl_->api->ReleaseMemoryInfo(impl_->cpu_mem_info);
        impl_->cpu_mem_info = nullptr;
    }
    if (impl_->env != nullptr) {
        impl_->api->ReleaseEnv(impl_->env);
        impl_->env = nullptr;
    }
    impl_->available = false;
}

bool OrtRuntime::available() const noexcept { return impl_ && impl_->available; }
std::uint32_t OrtRuntime::api_version() const noexcept { return impl_ ? impl_->api_version : 0u; }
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
    ActiveExecutionProvider active_ep = ActiveExecutionProvider::Cpu;
    bool allow_spinning_disabled = false;
    bool loaded_from_opt_cache = false;
    int graph_opt_level = -1;
    bool has_run_once = false;
    int intra_threads = 0;
    std::string model_name;
    std::string op_tracer_model_tag;
    // 缓存首轮确认的静态输出张量形状与元素数，供后续同形状调用预分配 OrtValue 零拷贝写入。
    std::vector<int64_t> cached_out_shape;
    std::size_t cached_out_elems = 0;

    void release() noexcept {
        if (session != nullptr && api != nullptr && g_ort_runtime_alive.load(std::memory_order_acquire)) {
            api->ReleaseSession(session);
        }
        session = nullptr;
        api = nullptr;
        active_ep = ActiveExecutionProvider::Cpu;
        allow_spinning_disabled = false;
        loaded_from_opt_cache = false;
        graph_opt_level = -1;
        has_run_once = false;
        intra_threads = 0;
        model_name.clear();
        op_tracer_model_tag.clear();
        cached_out_shape.clear();
        cached_out_elems = 0;
    }

    ~Impl() { release(); }
};

OrtSession::OrtSession() = default;
OrtSession::~OrtSession() { reset(); }

OrtSession::OrtSession(OrtSession&& other) noexcept {
    std::lock_guard<std::mutex> lock(other.mutex_);
    impl_ = std::move(other.impl_);
    loaded_flag_.store(impl_ && impl_->session != nullptr, std::memory_order_release);
    other.loaded_flag_.store(false, std::memory_order_release);
    outcome_hook_ = other.outcome_hook_;
    outcome_ctx_ = other.outcome_ctx_;
    other.outcome_hook_ = nullptr;
    other.outcome_ctx_ = nullptr;
}

OrtSession& OrtSession::operator=(OrtSession&& other) noexcept {
    if (this == &other) return *this;
    std::scoped_lock lock(mutex_, other.mutex_);
    if (impl_) impl_->release();
    impl_ = std::move(other.impl_);
    loaded_flag_.store(impl_ && impl_->session != nullptr, std::memory_order_release);
    other.loaded_flag_.store(false, std::memory_order_release);
    outcome_hook_ = other.outcome_hook_;
    outcome_ctx_ = other.outcome_ctx_;
    other.outcome_hook_ = nullptr;
    other.outcome_ctx_ = nullptr;
    return *this;
}

void OrtSession::set_outcome_hook(OutcomeHook hook, void* ctx) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    outcome_hook_ = hook;
    outcome_ctx_ = ctx;
}

void OrtSession::reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (impl_) impl_->release();
    loaded_flag_.store(false, std::memory_order_release);
}

bool OrtSession::loaded() const noexcept {
    return loaded_flag_.load(std::memory_order_acquire);
}

bool OrtSession::using_xnnpack() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_ && impl_->session != nullptr && impl_->active_ep == ActiveExecutionProvider::Xnnpack;
}

namespace {
// 仅在实际创建 ORT 会话且 allow_spinning=0 设置失败时锁存违约；
// 零会话冷启动态（纯视觉任务或 ACK 抢跑在 prepare_for_action 前发射）保持无违约，避免误杀。
std::atomic<bool> g_ort_spinning_violation{false};
std::atomic<std::uint64_t> g_ort_sessions_created{0};
// 进程级一次性 XNNPACK 降级提示锁存，避免多模型依次加载时每模型刷屏，也不静默吞掉注册错误。
std::atomic<bool> g_xnnpack_fallback_logged{false};
} // namespace

std::vector<ActiveExecutionProvider> build_ort_ep_chain(InferenceEp ep,
                                                        bool allow_ep_fallback,
                                                        bool xnnpack_disabled) {
    if (ep == InferenceEp::Cpu) {
        return {ActiveExecutionProvider::Cpu};
    }
    if (!allow_ep_fallback) {
        return xnnpack_disabled ? std::vector<ActiveExecutionProvider>{}
                                : std::vector<ActiveExecutionProvider>{ActiveExecutionProvider::Xnnpack};
    }
    std::vector<ActiveExecutionProvider> chain;
    if (!xnnpack_disabled) {
        chain.push_back(ActiveExecutionProvider::Xnnpack);
    }
    chain.push_back(ActiveExecutionProvider::Cpu);
    return chain;
}

bool ort_auto_uses_cpu_only() noexcept {
    return is_xnnpack_disabled_by_env();
}

bool emit_xnnpack_fallback_log_once(std::string_view raw_error) {
    if (g_xnnpack_fallback_logged.exchange(true, std::memory_order_acq_rel)) {
        return false;
    }
    const std::string detail = perception::onnx::sanitize_and_truncate_ep_error(raw_error);
    std::string msg = "当前 libonnxruntime.so 不支持或注册 XNNPACK EP 失败，将降级使用 CPU 后端（进程内仅提示一次）";
    if (!detail.empty()) {
        msg += ": " + detail;
    }
    perception::onnx::ModelDiagnostics::instance().emit_log(common::LogLevel::Warn, msg);
    return true;
}

void reset_xnnpack_fallback_log_once_for_test() noexcept {
    g_xnnpack_fallback_logged.store(false, std::memory_order_release);
}

bool ort_allow_spinning_disabled() noexcept {
    return !g_ort_spinning_violation.load(std::memory_order_acquire);
}

std::uint64_t ort_sessions_created_count() noexcept {
    return g_ort_sessions_created.load(std::memory_order_acquire);
}

void set_ort_allow_spinning_disabled_for_test(bool disabled) noexcept {
    g_ort_spinning_violation.store(!disabled, std::memory_order_release);
}

bool OrtSession::allow_spinning_disabled() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_ && impl_->session != nullptr && impl_->allow_spinning_disabled;
}

bool OrtSession::loaded_from_opt_cache() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_ && impl_->session != nullptr && impl_->loaded_from_opt_cache;
}

int OrtSession::graph_optimization_level() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return (impl_ && impl_->session != nullptr) ? impl_->graph_opt_level : -1;
}

ActiveExecutionProvider OrtSession::active_ep() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return (impl_ && impl_->session != nullptr) ? impl_->active_ep : ActiveExecutionProvider::Cpu;
}

int OrtSession::intra_threads() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return (impl_ && impl_->session != nullptr) ? impl_->intra_threads : 0;
}

const std::string& OrtSession::model_name() const noexcept {
    static const std::string kEmpty;
    std::lock_guard<std::mutex> lock(mutex_);
    return impl_ ? impl_->model_name : kEmpty;
}

std::vector<int64_t> OrtSession::input_shape(std::size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) return {};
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

std::vector<int64_t> OrtSession::output_shape(std::size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) return {};
    const ::OrtApi* api = impl_->api;
    if (api->SessionGetOutputTypeInfo == nullptr || api->CastTypeInfoToTensorInfo == nullptr ||
        api->GetDimensionsCount == nullptr || api->GetDimensions == nullptr) {
        return {};
    }
    TypeInfoGuard type_info(api);
    if (!consume_status(api, api->SessionGetOutputTypeInfo(impl_->session, index, type_info.out_ptr()), nullptr) ||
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
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) return {};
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

std::string OrtSession::output_name(std::size_t index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) return {};
    const ::OrtApi* api = impl_->api;
    if (api->GetAllocatorWithDefaultOptions == nullptr || api->SessionGetOutputName == nullptr ||
        api->AllocatorFree == nullptr) {
        return {};
    }
    ::OrtAllocator* allocator = nullptr;
    if (!consume_status(api, api->GetAllocatorWithDefaultOptions(&allocator), nullptr) || allocator == nullptr) {
        return {};
    }
    char* raw_name = nullptr;
    if (!consume_status(api, api->SessionGetOutputName(impl_->session, index, allocator, &raw_name), nullptr) ||
        raw_name == nullptr) {
        return {};
    }
    std::string name(raw_name);
    (void)consume_status(api, api->AllocatorFree(allocator, raw_name), nullptr);
    return name;
}

std::size_t OrtSession::output_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) return 0u;
    const ::OrtApi* api = impl_->api;
    if (api->SessionGetOutputCount == nullptr) return 0u;
    std::size_t count = 0u;
    if (!consume_status(api, api->SessionGetOutputCount(impl_->session, &count), nullptr)) {
        return 0u;
    }
    return count;
}

Result<void> OrtSession::load_result(const std::filesystem::path& model_path,
                                     int intra_threads,
                                     InferenceEp ep,
                                     bool allow_ep_fallback) {
    if (model_path.empty()) {
        return Result<void>::failure(ErrorCode::ModelFileMissing, "empty model path");
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(model_path, ec) || ec) {
        const auto u8name = model_path.filename().u8string();
        return Result<void>::failure(ErrorCode::ModelFileMissing,
                                     "model file not found: " + std::string(u8name.begin(), u8name.end()));
    }

    OrtRuntime& runtime = OrtRuntime::instance();
    if (!runtime.available() || !runtime.impl_ || runtime.impl_->api == nullptr || runtime.impl_->env == nullptr) {
        const std::string& msg = runtime.last_error();
        return Result<void>::failure(ErrorCode::EnvRuntimeUnavailable,
                                     msg.empty() ? "ONNX Runtime unavailable" : msg);
    }

    const ::OrtApi* api = runtime.impl_->api;
    const int threads = std::max(1, intra_threads);

    auto try_create = [&](ActiveExecutionProvider target_ep, std::string& err) -> std::unique_ptr<Impl> {
        using perception::onnx::OrtCacheLoadMode;
        const std::filesystem::path cache_file =
            perception::onnx::resolve_ort_opt_cache_path(model_path, target_ep, runtime.version_string());
        auto build_session = [&](const std::filesystem::path& src_path,
                                 const std::filesystem::path& write_opt_tmp_path,
                                 OrtCacheLoadMode cache_mode,
                                 std::string& local_err) -> std::unique_ptr<Impl> {
            SessionOptionsGuard opts(api);
            if (!consume_status(api, api->CreateSessionOptions(opts.out_ptr()), &local_err)) {
                return nullptr;
            }
            // 关闭 ORT 忙等自旋并启用 denormal-as-zero 消除次正规数软件陷阱减速。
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
                if (::OrtStatus* st = api->AddSessionConfigEntry(opts.get(), "session.set_denormal_as_zero", "1");
                    st != nullptr) {
                    api->ReleaseStatus(st);
                }
            }
            const bool spin_disabled = intra_spin_disabled && inter_spin_disabled;

            ActiveExecutionProvider attached_ep = ActiveExecutionProvider::Cpu;
            if (target_ep == ActiveExecutionProvider::Xnnpack) {
                if (is_xnnpack_disabled_by_env() || api->SessionOptionsAppendExecutionProvider == nullptr) {
                    local_err = "XNNPACK disabled or unavailable";
                    return nullptr;
                }
                const std::string thread_str = std::to_string(threads);
                const char* ep_keys[1] = {"intra_op_num_threads"};
                const char* ep_vals[1] = {thread_str.c_str()};
                if (!consume_status(
                        api, api->SessionOptionsAppendExecutionProvider(opts.get(), "XNNPACK", ep_keys, ep_vals, 1u),
                        &local_err)) {
                    return nullptr;
                }
                attached_ep = ActiveExecutionProvider::Xnnpack;
            }

            // 命中已优化缓存文件必须使用 ORT_DISABLE_ALL 跳过重复图优化；仅首次从原始 .onnx 编译缓存时启用 ORT_ENABLE_ALL。
            const int opt_level_val = perception::onnx::ort_graph_opt_level_for_mode(cache_mode);
            const auto opt_level = static_cast<::GraphOptimizationLevel>(opt_level_val);
            const int ort_intra_threads = (attached_ep == ActiveExecutionProvider::Xnnpack) ? 1 : threads;
            if (!consume_status(api, api->SetIntraOpNumThreads(opts.get(), ort_intra_threads), &local_err) ||
                !consume_status(api, api->SetInterOpNumThreads(opts.get(), 1), &local_err) ||
                !consume_status(api, api->SetSessionExecutionMode(opts.get(), ORT_SEQUENTIAL), &local_err) ||
                !consume_status(api, api->SetSessionGraphOptimizationLevel(opts.get(), opt_level), &local_err)) {
                return nullptr;
            }
            if (cache_mode == OrtCacheLoadMode::GenerateFromRawModel &&
                !write_opt_tmp_path.empty() && api->SetOptimizedModelFilePath != nullptr) {
                std::string opt_path_err;
#ifdef _WIN32
                const std::wstring wtmp = write_opt_tmp_path.wstring();
                if (!consume_status(api, api->SetOptimizedModelFilePath(opts.get(), wtmp.c_str()), &opt_path_err)) {
#else
                const std::string utmp = write_opt_tmp_path.string();
                if (!consume_status(api, api->SetOptimizedModelFilePath(opts.get(), utmp.c_str()), &opt_path_err)) {
#endif
                    perception::onnx::ModelDiagnostics::instance().emit_log(
                        common::LogLevel::Warn,
                        "设置 ORT 优化图缓存写出路径失败，本次将跳过写缓存: " +
                            perception::onnx::sanitize_and_truncate_ep_error(opt_path_err));
                }
            }

            SessionGuard new_session(api);
            // 创建 ORT 会话期间绑定中核亲和性：Linux/Android 上 ORT 新建的 intra-op 线程池 worker 会继承
            // 父线程亲和掩码，从源头避开 Prime 超大核 Turbo 功耗飙升与 A520 小核拖尾；析构自动还原调用线程。
            const ScopedCpuAffinity session_create_affinity;
#ifdef _WIN32
            const std::wstring wpath = src_path.wstring();
            const bool created = consume_status(
                api, api->CreateSession(runtime.impl_->env, wpath.c_str(), opts.get(), new_session.out_ptr()), &local_err);
#else
            const std::string upath = src_path.string();
            const bool created = consume_status(
                api, api->CreateSession(runtime.impl_->env, upath.c_str(), opts.get(), new_session.out_ptr()), &local_err);
#endif
            if (!created || new_session.get() == nullptr) {
                return nullptr;
            }
            auto next = std::make_unique<Impl>();
            next->api = api;
            next->session = new_session.release();
            next->active_ep = attached_ep;
            next->allow_spinning_disabled = spin_disabled;
            next->loaded_from_opt_cache = (cache_mode == OrtCacheLoadMode::LoadPreOptimizedCache);
            next->graph_opt_level = opt_level_val;
            next->intra_threads = threads;
            return next;
        };

        // 命中已验证的优化图缓存时以 ORT_DISABLE_ALL 直接加载（不覆写自身）；加载异常则清理坏缓存、打日志并无感回退原模型。
        if (!cache_file.empty() && perception::onnx::is_valid_ort_cache_file(cache_file)) {
            std::string cache_err;
            if (auto cached_impl = build_session(cache_file, {}, OrtCacheLoadMode::LoadPreOptimizedCache, cache_err);
                cached_impl != nullptr) {
                return cached_impl;
            }
            perception::onnx::ModelDiagnostics::instance().emit_log(
                common::LogLevel::Warn,
                "ORT 优化图缓存加载失败，清理并回退原模型: " +
                    perception::onnx::sanitize_and_truncate_ep_error(cache_err));
            std::error_code rec;
            std::filesystem::remove(cache_file, rec);
        }

        // 未命中缓存时写入临时文件并原子 rename，避免并发/强杀留下半截缓存文件污染后续启动。
        std::filesystem::path tmp_path;
        if (!cache_file.empty()) {
            std::error_code dec;
            std::filesystem::create_directories(cache_file.parent_path(), dec);
            if (!dec) {
                tmp_path = perception::onnx::make_ort_cache_tmp_path(cache_file);
            }
        }
        auto built = build_session(model_path, tmp_path, OrtCacheLoadMode::GenerateFromRawModel, err);
        if (!tmp_path.empty()) {
            std::error_code rec;
            if (built != nullptr && perception::onnx::is_valid_ort_cache_file(tmp_path)) {
                if (perception::onnx::replace_ort_cache_file_atomic(tmp_path, cache_file)) {
                    (void)perception::onnx::prune_ort_cache_dir(cache_file.parent_path(), cache_file);
                } else {
                    std::filesystem::remove(tmp_path, rec);
                }
            } else {
                std::filesystem::remove(tmp_path, rec);
            }
        }
        return built;
    };

    // 构建后端尝试链：Auto 下对纯 FP16 激活图或未标记 s8s8 的旧版 U8S8 *_int8.onnx 自动跳过 XNNPACK 直走 CPU EP。
    const bool xnnpack_disabled = is_xnnpack_disabled_by_env();
    bool skip_xnn_for_legacy_int8 = false;
    if ((ep == InferenceEp::Auto || ep == InferenceEp::Ncnn) && !xnnpack_disabled) {
        std::string skip_reason;
        if (!should_use_xnnpack_for_model(model_path, &skip_reason)) {
            skip_xnn_for_legacy_int8 = true;
            const auto u8name = model_path.filename().u8string();
            const std::string fname(reinterpret_cast<const char*>(u8name.data()), u8name.size());
            perception::onnx::ModelDiagnostics::instance().emit_log(
                common::LogLevel::Info,
                "Auto 跳过 XNNPACK 直走 CPU EP: model=" + fname + " reason=" + skip_reason);
        }
    }
    const std::vector<ActiveExecutionProvider> ep_chain =
        build_ort_ep_chain(ep, allow_ep_fallback, xnnpack_disabled || skip_xnn_for_legacy_int8);
    if (ep_chain.empty()) {
        return Result<void>::failure(ErrorCode::ModelEpFallback, "XNNPACK disabled by environment");
    }

    std::unique_ptr<Impl> created_impl;
    std::string last_err;
    std::string xnnpack_fail_err;
    for (ActiveExecutionProvider cand : ep_chain) {
        std::string attempt_err;
        created_impl = try_create(cand, attempt_err);
        if (created_impl != nullptr) {
            break;
        }
        if (cand == ActiveExecutionProvider::Xnnpack && !attempt_err.empty()) {
            xnnpack_fail_err = attempt_err;
        }
        if (!attempt_err.empty()) {
            if (!last_err.empty()) last_err += "; ";
            last_err += std::string(active_ep_to_string(cand)) + ": " + attempt_err;
        }
    }

    if (!created_impl) {
        return Result<void>::failure(ErrorCode::ModelLoadFailed,
                                     last_err.empty() ? "failed to create ORT session" : last_err);
    }
    if (created_impl->active_ep == ActiveExecutionProvider::Cpu && !xnnpack_fail_err.empty()) {
        (void)emit_xnnpack_fallback_log_once(xnnpack_fail_err);
    }

    {
        const auto u8stem = model_path.stem().u8string();
        std::string stem(u8stem.begin(), u8stem.end());
        const auto parent_u8 = model_path.parent_path().filename().u8string();
        std::string parent(parent_u8.begin(), parent_u8.end());
        if (!parent.empty() && parent != "model" && parent != "models" && parent != "." && parent != "..") {
            created_impl->model_name = parent + "/" + stem;
        } else {
            created_impl->model_name = stem.empty() ? "ort_model" : stem;
        }
        // 为 OperationTracer 预计算归一化白名单 tag（如 detect/fishing/fish_det -> detect_fishing_fish_det），
        // 保持 model_name 原样供 ModelMetricsRegistry 使用不破坏兼容。
        created_impl->op_tracer_model_tag = common::normalize_op_tag(created_impl->model_name, "ort_model");
    }

    const std::string created_model_name = created_impl->model_name;
    const bool spin_ok = created_impl->allow_spinning_disabled;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (impl_) impl_->release();
        impl_ = std::move(created_impl);
        loaded_flag_.store(impl_ && impl_->session != nullptr, std::memory_order_release);
    }
    const std::uint64_t created_seq = g_ort_sessions_created.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (!spin_ok) {
        g_ort_spinning_violation.store(true, std::memory_order_release);
        perception::onnx::ModelDiagnostics::instance().emit_log(
            common::LogLevel::Error,
            "ORT 会话禁用线程自旋失败 (session.*_op.allow_spinning=0): model=" + created_model_name +
                " session_seq=" + std::to_string(created_seq) + "，已锁存自旋违约标记");
    }
    return Result<void>::success();
}

bool OrtSession::load(const std::filesystem::path& model_path,
                      int intra_threads,
                      std::string* err_out,
                      InferenceEp ep) {
    auto res = load_result(model_path, intra_threads, ep);
    if (!res.ok()) {
        if (err_out != nullptr) *err_out = res.error;
        return false;
    }
    if (err_out != nullptr) err_out->clear();
    return true;
}

Result<void> OrtSession::run_float_into_result(const char* input_name,
                                               const float* input_data,
                                               const std::vector<int64_t>& input_shape,
                                               const char* output_name,
                                               std::vector<float>& out_buf,
                                               std::vector<int64_t>& out_shape,
                                               double* elapsed_ms_out) const {
    out_shape.clear();
    if (elapsed_ms_out != nullptr) *elapsed_ms_out = 0.0;

    if (input_name == nullptr || input_name[0] == '\0' || output_name == nullptr || output_name[0] == '\0') {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_name or output_name is empty");
    }
    if (input_data == nullptr || input_shape.empty()) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_data or input_shape is empty");
    }

    std::size_t elem_count = 1;
    for (int64_t dim : input_shape) {
        if (dim <= 0) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_shape contains non-positive dimension");
        }
        const auto udim = static_cast<std::size_t>(dim);
        if (elem_count > std::numeric_limits<std::size_t>::max() / udim) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_shape element count overflow");
        }
        elem_count *= udim;
    }
    if (elem_count > std::numeric_limits<std::size_t>::max() / sizeof(float)) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input byte size overflow");
    }

    OrtRuntime& runtime = OrtRuntime::instance();
    if (!runtime.available() || !runtime.impl_ || runtime.impl_->cpu_mem_info == nullptr) {
        return Result<void>::failure(ErrorCode::EnvRuntimeUnavailable, "ONNX Runtime unavailable");
    }

    std::string metric_model_name;
    double elapsed_ms = 0.0;
    bool run_ok = false;
    std::string run_err;
    ErrorCode err_code = ErrorCode::None;
    OutcomeHook hook = nullptr;
    void* hook_ctx = nullptr;

    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "OrtSession is not loaded");
        }
        const ::OrtApi* api = impl_->api;
        metric_model_name = impl_->model_name;
        const std::string op_tracer_model_tag =
            impl_->op_tracer_model_tag.empty()
                ? common::normalize_op_tag(metric_model_name, "ort_model")
                : impl_->op_tracer_model_tag;
        const ActiveExecutionProvider run_ep = impl_->active_ep;
        hook = outcome_hook_;
        hook_ctx = outcome_ctx_;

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
                &run_err)) {
            return Result<void>::failure(ErrorCode::ModelInferFailed, std::move(run_err));
        }

        const char* input_names[1] = {input_name};
        const char* output_names[1] = {output_name};
        const ::OrtValue* input_values[1] = {input_val.get()};
        ::OrtValue* raw_outputs[1] = {nullptr};

        // 零拷贝快路径：若已知静态输出形状且未更换、且输出与输入无内存区间重叠，直接绑定 out_buf 给 ORT 写入。
        ValueGuard prealloc_out(api);
        bool used_prealloc = false;
        bool out_aliases_input = false;
        if (out_buf.data() != nullptr && (out_buf.size() > 0u || out_buf.capacity() > 0u)) {
            const std::size_t out_span = std::max(out_buf.size(), out_buf.capacity());
            const auto in_begin = reinterpret_cast<std::uintptr_t>(input_data);
            const auto in_end = in_begin + elem_count * sizeof(float);
            const auto out_begin = reinterpret_cast<std::uintptr_t>(out_buf.data());
            const auto out_end = out_begin + out_span * sizeof(float);
            out_aliases_input = (in_begin < out_end) && (out_begin < in_end);
        }
        if (!out_aliases_input && impl_->cached_out_elems > 0u && !impl_->cached_out_shape.empty()) {
            out_buf.resize(impl_->cached_out_elems);
            if (consume_status(
                    api,
                    api->CreateTensorWithDataAsOrtValue(runtime.impl_->cpu_mem_info,
                                                         out_buf.data(),
                                                         impl_->cached_out_elems * sizeof(float),
                                                         impl_->cached_out_shape.data(),
                                                         impl_->cached_out_shape.size(),
                                                         ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
                                                         prealloc_out.out_ptr()),
                    nullptr)) {
                raw_outputs[0] = prealloc_out.get();
                used_prealloc = true;
            }
        }

        const char* ep_tag = (run_ep == ActiveExecutionProvider::Xnnpack) ? "XNNPACK" : "CPU";
        // 仅在输入张量构造成功、即将调用 api->Run 时才标记 has_run_once，避免前置校验失败丢弃首推 cold=true。
        const bool is_cold_run = !impl_->has_run_once;
        impl_->has_run_once = true;
        {
            // 推理期将当前调用线程也收窄至中核能效集群，退出推理作用域即刻恢复原掩码，零副作用。
            const ScopedCpuAffinity infer_affinity;
            common::ScopedOpSpan op_span(common::OpCategory::Inference, op_tracer_model_tag);
            op_span.set_inference_meta(ep_tag, is_cold_run);
            const auto t0 = std::chrono::steady_clock::now();
            run_ok = consume_status(
                api,
                api->Run(impl_->session, nullptr, input_names, input_values, 1u, output_names, 1u, raw_outputs),
                &run_err);
            const auto t1 = std::chrono::steady_clock::now();
            elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

            if (!run_ok && used_prealloc) {
                // 若模型输出动态变化导致预分配形状不匹配，清空缓存并自动以 ORT 托管输出重试一次。
                impl_->cached_out_shape.clear();
                impl_->cached_out_elems = 0;
                prealloc_out.reset();
                raw_outputs[0] = nullptr;
                run_err.clear();
                used_prealloc = false;
                const auto rt0 = std::chrono::steady_clock::now();
                run_ok = consume_status(
                    api,
                    api->Run(impl_->session, nullptr, input_names, input_values, 1u, output_names, 1u, raw_outputs),
                    &run_err);
                const auto rt1 = std::chrono::steady_clock::now();
                elapsed_ms = std::chrono::duration<double, std::milli>(rt1 - rt0).count();
            }
            if (!run_ok) {
                op_span.mark_error();
            }
        }

        ValueGuard owned_output(api, used_prealloc ? nullptr : raw_outputs[0]);
        ::OrtValue* active_out = used_prealloc ? prealloc_out.get() : owned_output.get();

        if (!run_ok || active_out == nullptr) {
            err_code = ErrorCode::ModelInferFailed;
            if (run_err.empty()) run_err = "ORT Run failed or returned null output";
            run_ok = false;
        } else if (used_prealloc) {
            out_shape = impl_->cached_out_shape;
        } else {
            int is_tensor = 0;
            TensorInfoGuard shape_info(api);
            ONNXTensorElementDataType elem_type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
            std::size_t dim_count = 0;
            std::size_t out_elem_count = 0;
            if (!consume_status(api, api->IsTensor(active_out, &is_tensor), &run_err) || is_tensor == 0) {
                err_code = ErrorCode::ModelShapeMismatch;
                if (run_err.empty()) run_err = "ORT output is not a tensor";
                run_ok = false;
            } else if (!consume_status(api, api->GetTensorTypeAndShape(active_out, shape_info.out_ptr()), &run_err) ||
                       shape_info.get() == nullptr ||
                       !consume_status(api, api->GetTensorElementType(shape_info.get(), &elem_type), &run_err)) {
                err_code = ErrorCode::ModelShapeMismatch;
                run_ok = false;
            } else if (elem_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                err_code = ErrorCode::ModelShapeMismatch;
                run_err = "ORT output tensor element type is not float32";
                run_ok = false;
            } else if (!consume_status(api, api->GetDimensionsCount(shape_info.get(), &dim_count), &run_err)) {
                err_code = ErrorCode::ModelShapeMismatch;
                run_ok = false;
            } else {
                out_shape.resize(dim_count);
                if ((dim_count > 0u &&
                     !consume_status(api, api->GetDimensions(shape_info.get(), out_shape.data(), dim_count), &run_err)) ||
                    !consume_status(api, api->GetTensorShapeElementCount(shape_info.get(), &out_elem_count), &run_err)) {
                    out_shape.clear();
                    err_code = ErrorCode::ModelShapeMismatch;
                    run_ok = false;
                } else if (out_elem_count > 0u) {
                    void* raw_data = nullptr;
                    if (!consume_status(api, api->GetTensorMutableData(active_out, &raw_data), &run_err) ||
                        raw_data == nullptr) {
                        out_shape.clear();
                        err_code = ErrorCode::ModelInferFailed;
                        if (run_err.empty()) run_err = "ORT output tensor data pointer is null";
                        run_ok = false;
                    } else {
                        out_buf.resize(out_elem_count);
                        std::memcpy(out_buf.data(), raw_data, out_elem_count * sizeof(float));
                        bool positive_dims = !out_shape.empty();
                        for (int64_t d : out_shape) {
                            if (d <= 0) positive_dims = false;
                        }
                        if (positive_dims) {
                            impl_->cached_out_shape = out_shape;
                            impl_->cached_out_elems = out_elem_count;
                        }
                    }
                } else {
                    out_buf.clear();
                }
            }
        }
    } // 严格在释放 OrtSession::mutex_ 后再记录全局指标与运行期熔断回调，消除双锁竞争！

    if (elapsed_ms_out != nullptr) *elapsed_ms_out = elapsed_ms;
    ModelMetricsRegistry::instance().record(metric_model_name, elapsed_ms, run_ok);
    if (hook != nullptr) {
        hook(hook_ctx, run_ok, elapsed_ms);
    }
    if (!run_ok) {
        return Result<void>::failure(err_code == ErrorCode::None ? ErrorCode::ModelInferFailed : err_code,
                                     std::move(run_err));
    }
    return Result<void>::success();
}

Result<void> OrtSession::run_float_multi_into_result(const char* input_name,
                                                     const float* input_data,
                                                     const std::vector<int64_t>& input_shape,
                                                     const MultiOutputTarget* outputs,
                                                     std::size_t output_count,
                                                     double* elapsed_ms_out) const {
    if (elapsed_ms_out != nullptr) *elapsed_ms_out = 0.0;
    if (input_name == nullptr || input_name[0] == '\0' || outputs == nullptr || output_count == 0u) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_name or outputs is empty");
    }
    if (input_data == nullptr || input_shape.empty()) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_data or input_shape is empty");
    }
    for (std::size_t i = 0; i < output_count; ++i) {
        if (outputs[i].output_name == nullptr || outputs[i].output_name[0] == '\0' ||
            outputs[i].out_buf == nullptr || outputs[i].out_shape == nullptr) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "multi-output target is null or unnamed");
        }
        outputs[i].out_shape->clear();
    }

    std::size_t elem_count = 1u;
    for (int64_t dim : input_shape) {
        if (dim <= 0) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_shape contains non-positive dimension");
        }
        const auto udim = static_cast<std::size_t>(dim);
        if (elem_count > std::numeric_limits<std::size_t>::max() / udim) {
            return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input_shape element count overflow");
        }
        elem_count *= udim;
    }
    if (elem_count > std::numeric_limits<std::size_t>::max() / sizeof(float)) {
        return Result<void>::failure(ErrorCode::ModelShapeMismatch, "input byte size overflow");
    }

    OrtRuntime& runtime = OrtRuntime::instance();
    if (!runtime.available() || !runtime.impl_ || runtime.impl_->cpu_mem_info == nullptr) {
        return Result<void>::failure(ErrorCode::EnvRuntimeUnavailable, "ONNX Runtime unavailable");
    }

    std::string metric_model_name;
    double elapsed_ms = 0.0;
    bool run_ok = false;
    std::string run_err;
    ErrorCode err_code = ErrorCode::None;
    OutcomeHook hook = nullptr;
    void* hook_ctx = nullptr;

    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!impl_ || impl_->session == nullptr || impl_->api == nullptr) {
            return Result<void>::failure(ErrorCode::ModelLoadFailed, "OrtSession is not loaded");
        }
        const ::OrtApi* api = impl_->api;
        metric_model_name = impl_->model_name;
        const std::string op_tracer_model_tag =
            impl_->op_tracer_model_tag.empty()
                ? common::normalize_op_tag(metric_model_name, "ort_model")
                : impl_->op_tracer_model_tag;
        const ActiveExecutionProvider run_ep = impl_->active_ep;
        hook = outcome_hook_;
        hook_ctx = outcome_ctx_;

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
                &run_err)) {
            return Result<void>::failure(ErrorCode::ModelInferFailed, std::move(run_err));
        }

        const char* input_names[1] = {input_name};
        const ::OrtValue* input_values[1] = {input_val.get()};
        std::vector<const char*> output_names(output_count, nullptr);
        for (std::size_t i = 0; i < output_count; ++i) {
            output_names[i] = outputs[i].output_name;
        }
        std::vector<::OrtValue*> raw_outputs(output_count, nullptr);

        // RAII 兜底释放全部 ORT 输出句柄，杜绝任意分支早退泄漏。
        struct MultiValueGuard {
            const ::OrtApi* api = nullptr;
            std::vector<::OrtValue*>* ptrs = nullptr;
            ~MultiValueGuard() noexcept {
                if (api != nullptr && ptrs != nullptr && api->ReleaseValue != nullptr) {
                    for (::OrtValue* v : *ptrs) {
                        if (v != nullptr) {
                            api->ReleaseValue(v);
                        }
                    }
                }
            }
        } out_guard{api, &raw_outputs};

        const char* ep_tag = (run_ep == ActiveExecutionProvider::Xnnpack) ? "XNNPACK" : "CPU";
        const bool is_cold_run = !impl_->has_run_once;
        impl_->has_run_once = true;
        {
            const ScopedCpuAffinity infer_affinity;
            common::ScopedOpSpan op_span(common::OpCategory::Inference, op_tracer_model_tag);
            op_span.set_inference_meta(ep_tag, is_cold_run);
            const auto t0 = std::chrono::steady_clock::now();
            run_ok = consume_status(
                api,
                api->Run(impl_->session,
                         nullptr,
                         input_names,
                         input_values,
                         1u,
                         output_names.data(),
                         output_count,
                         raw_outputs.data()),
                &run_err);
            const auto t1 = std::chrono::steady_clock::now();
            elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            if (!run_ok) {
                op_span.mark_error();
            }
        }

        if (!run_ok) {
            err_code = ErrorCode::ModelInferFailed;
            if (run_err.empty()) run_err = "ORT multi-output Run failed";
        } else {
            for (std::size_t i = 0; i < output_count; ++i) {
                ::OrtValue* active_out = raw_outputs[i];
                if (active_out == nullptr) {
                    err_code = ErrorCode::ModelInferFailed;
                    run_err = "ORT output[" + std::to_string(i) + "] is null";
                    run_ok = false;
                    break;
                }
                int is_tensor = 0;
                TensorInfoGuard shape_info(api);
                ONNXTensorElementDataType elem_type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
                std::size_t dim_count = 0u;
                std::size_t out_elem_count = 0u;
                if (!consume_status(api, api->IsTensor(active_out, &is_tensor), &run_err) || is_tensor == 0) {
                    err_code = ErrorCode::ModelShapeMismatch;
                    if (run_err.empty()) run_err = "ORT output is not a tensor";
                    run_ok = false;
                    break;
                }
                if (!consume_status(api, api->GetTensorTypeAndShape(active_out, shape_info.out_ptr()), &run_err) ||
                    shape_info.get() == nullptr ||
                    !consume_status(api, api->GetTensorElementType(shape_info.get(), &elem_type), &run_err)) {
                    err_code = ErrorCode::ModelShapeMismatch;
                    run_ok = false;
                    break;
                }
                if (elem_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                    err_code = ErrorCode::ModelShapeMismatch;
                    run_err = "ORT output tensor element type is not float32";
                    run_ok = false;
                    break;
                }
                if (!consume_status(api, api->GetDimensionsCount(shape_info.get(), &dim_count), &run_err)) {
                    err_code = ErrorCode::ModelShapeMismatch;
                    run_ok = false;
                    break;
                }
                std::vector<int64_t>& dst_shape = *outputs[i].out_shape;
                std::vector<float>& dst_buf = *outputs[i].out_buf;
                dst_shape.resize(dim_count);
                if ((dim_count > 0u &&
                     !consume_status(api, api->GetDimensions(shape_info.get(), dst_shape.data(), dim_count), &run_err)) ||
                    !consume_status(api, api->GetTensorShapeElementCount(shape_info.get(), &out_elem_count), &run_err)) {
                    dst_shape.clear();
                    err_code = ErrorCode::ModelShapeMismatch;
                    run_ok = false;
                    break;
                }
                if (out_elem_count > 0u) {
                    void* raw_data = nullptr;
                    if (!consume_status(api, api->GetTensorMutableData(active_out, &raw_data), &run_err) ||
                        raw_data == nullptr) {
                        dst_shape.clear();
                        err_code = ErrorCode::ModelInferFailed;
                        if (run_err.empty()) run_err = "ORT output tensor data pointer is null";
                        run_ok = false;
                        break;
                    }
                    dst_buf.resize(out_elem_count);
                    std::memcpy(dst_buf.data(), raw_data, out_elem_count * sizeof(float));
                } else {
                    dst_buf.clear();
                }
            }
        }
    }

    if (elapsed_ms_out != nullptr) *elapsed_ms_out = elapsed_ms;
    ModelMetricsRegistry::instance().record(metric_model_name, elapsed_ms, run_ok);
    if (hook != nullptr) {
        hook(hook_ctx, run_ok, elapsed_ms);
    }
    if (!run_ok) {
        return Result<void>::failure(err_code == ErrorCode::None ? ErrorCode::ModelInferFailed : err_code,
                                     std::move(run_err));
    }
    return Result<void>::success();
}

bool OrtSession::run_float_into(const char* input_name,
                                const float* input_data,
                                const std::vector<int64_t>& input_shape,
                                const char* output_name,
                                std::vector<float>& out_buf,
                                std::vector<int64_t>& out_shape,
                                std::string* err_out,
                                double* elapsed_ms_out) const {
    auto res = run_float_into_result(input_name, input_data, input_shape, output_name,
                                     out_buf, out_shape, elapsed_ms_out);
    if (!res.ok()) {
        if (err_out != nullptr) *err_out = res.error;
        return false;
    }
    if (err_out != nullptr) err_out->clear();
    return true;
}

bool OrtSession::run_float(const char* input_name,
                           const float* input_data,
                           const std::vector<int64_t>& input_shape,
                           const char* output_name,
                           std::vector<float>& out_data,
                           std::vector<int64_t>& out_shape,
                           std::string* err_out) const {
    out_data.clear();
    return run_float_into(input_name, input_data, input_shape, output_name, out_data, out_shape, err_out);
}

ModelPrecision parse_model_precision(std::string_view text) noexcept {
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) return ModelPrecision::Auto;
    const std::string lower = common::to_lower_ascii(trimmed);
    if (lower == "fp32") return ModelPrecision::Fp32;
    if (lower == "fp16") return ModelPrecision::Fp16;
    if (lower == "int8") return ModelPrecision::Int8;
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
    const std::string_view trimmed = common::trim_ascii_view(text);
    if (trimmed.empty()) return std::nullopt;

    std::bitset<256> seen{};
    std::size_t pos = 0;
    while (pos <= trimmed.size()) {
        const std::size_t comma = trimmed.find(',', pos);
        const std::string_view token = common::trim_ascii_view(
            (comma == std::string_view::npos) ? trimmed.substr(pos) : trimmed.substr(pos, comma - pos));
        if (token.empty()) return std::nullopt;

        const std::size_t dash = token.find('-');
        if (dash == std::string_view::npos) {
            const auto cpu = parse_decimal_uint_bounded(token, kMaxSupportedCpuIndex);
            if (!cpu.has_value()) return std::nullopt;
            seen.set(static_cast<std::size_t>(*cpu));
        } else {
            if (token.find('-', dash + 1u) != std::string_view::npos) return std::nullopt;
            const auto start =
                parse_decimal_uint_bounded(common::trim_ascii_view(token.substr(0, dash)), kMaxSupportedCpuIndex);
            const auto end =
                parse_decimal_uint_bounded(common::trim_ascii_view(token.substr(dash + 1u)), kMaxSupportedCpuIndex);
            if (!start.has_value() || !end.has_value() || *start > *end) return std::nullopt;
            for (int i = *start; i <= *end; ++i) seen.set(static_cast<std::size_t>(i));
        }
        if (comma == std::string_view::npos) break;
        pos = comma + 1u;
    }

    const std::size_t count = seen.count();
    if (count == 0u || count > 256u) return std::nullopt;
    return static_cast<int>(count);
}

int probe_real_cpu_cores_from_dir(const std::filesystem::path& sys_cpu_dir,
                                  unsigned int fallback_hw_concurrency) noexcept {
    if (!sys_cpu_dir.empty()) {
        if (const auto possible = read_small_text_file(sys_cpu_dir / "possible"); possible.has_value()) {
            if (const auto parsed = parse_cpu_range_list(*possible); parsed.has_value()) return *parsed;
        }
        if (const auto present = read_small_text_file(sys_cpu_dir / "present"); present.has_value()) {
            if (const auto parsed = parse_cpu_range_list(*present); parsed.has_value()) return *parsed;
        }
        std::error_code ec;
        if (std::filesystem::is_directory(sys_cpu_dir, ec) && !ec) {
            int cpu_dirs = 0;
            for (const auto& entry : std::filesystem::directory_iterator(sys_cpu_dir, ec)) {
                if (ec) break;
                std::error_code dir_ec;
                if (!entry.is_directory(dir_ec) || dir_ec) continue;
                const std::string name = entry.path().filename().string();
                if (is_cpu_index_dir_name(name)) {
                    ++cpu_dirs;
                    if (cpu_dirs > 256) {
                        cpu_dirs = 0;
                        break;
                    }
                }
            }
            if (cpu_dirs >= 1 && cpu_dirs <= 256) return cpu_dirs;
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
    if (const auto env_threads = common::get_runtime_env("PETIT_ORT_THREADS");
        env_threads.has_value() && !env_threads->empty()) {
        const std::string_view trimmed = common::trim_ascii_view(*env_threads);
        if (const auto parsed = parse_decimal_uint_bounded(trimmed, 1024); parsed.has_value()) {
            configured = *parsed;
        } else if (!trimmed.empty() && trimmed.front() >= '0' && trimmed.front() <= '9') {
            bool all_digits = true;
            for (char ch : trimmed) {
                if (ch < '0' || ch > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) configured = 1024;
        }
    }
    return InferenceConfig::from_cores(real_cores, configured);
}

} // namespace petit
