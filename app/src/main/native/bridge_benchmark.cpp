#include <jni.h>

#include <algorithm>
#include <cstdint>
#include <dlfcn.h>
#include <mutex>
#include <string>

#ifdef __ANDROID__
#include <android/log.h>
#define BENCH_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "PetitBenchmarkJNI", __VA_ARGS__)
#else
#define BENCH_LOGW(...) ((void)0)
#endif

namespace {

using RunOnnxBenchmarkFn = char* (*)(const char* models_dir,
                                     int32_t threads,
                                     int32_t warmup,
                                     int32_t runs);
using FreeStringFn = void (*)(char* str);

struct InprocBenchmarkApi {
    RunOnnxBenchmarkFn run_fn = nullptr;
    FreeStringFn free_fn = nullptr;
};

std::string json_escape(const std::string& raw) {
    std::string out;
    out.reserve(raw.size() + 8u);
    for (unsigned char ch : raw) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20u) {
                out += ' ';
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    return out;
}

std::string make_error_json(const char* error_code,
                            const std::string& error_msg,
                            int32_t warmup,
                            int32_t runs) {
    return std::string("{\"schema_version\":1,\"tool\":\"petit.benchmark\",\"ok\":false,\"error_code\":\"") +
           error_code + "\",\"error\":\"" + json_escape(error_msg) +
           "\",\"iterations\":" + std::to_string(std::clamp(runs, 1, 200)) +
           ",\"warmup\":" + std::to_string(std::clamp(warmup, 0, 100)) +
           ",\"models\":[],\"thresholds_ms\":{\"excellent\":40.0,\"good\":75.0,\"fair\":120.0}}";
}

// 动态查找进程内 libpetit_agent_inproc.so 导出的测速 C 接口，避免 libbridge.so 硬链接增大安装包体积。
InprocBenchmarkApi resolve_inproc_benchmark_api(std::string& err_out) {
    InprocBenchmarkApi api{};
    auto lookup = [&](void* handle) -> bool {
        if (handle == nullptr) return false;
        auto* run_sym = reinterpret_cast<RunOnnxBenchmarkFn>(
            dlsym(handle, "petit_agent_inproc_run_onnx_benchmark"));
        auto* free_sym = reinterpret_cast<FreeStringFn>(
            dlsym(handle, "petit_agent_inproc_free_string"));
        if (run_sym != nullptr && free_sym != nullptr) {
            api.run_fn = run_sym;
            api.free_fn = free_sym;
            return true;
        }
        return false;
    };

    if (lookup(RTLD_DEFAULT)) {
        return api;
    }

    static std::mutex dl_mu;
    static void* cached_handle = nullptr;
    std::lock_guard<std::mutex> lk(dl_mu);
    if (cached_handle != nullptr && lookup(cached_handle)) {
        return api;
    }

    void* h = dlopen("libpetit_agent_inproc.so", RTLD_NOW | RTLD_LOCAL);
    if (h == nullptr) {
        Dl_info info{};
        if (dladdr(reinterpret_cast<const void*>(&resolve_inproc_benchmark_api), &info) != 0 &&
            info.dli_fname != nullptr) {
            std::string self_path(info.dli_fname);
            const std::size_t slash = self_path.find_last_of('/');
            if (slash != std::string::npos) {
                const std::string sibling = self_path.substr(0u, slash + 1u) + "libpetit_agent_inproc.so";
                h = dlopen(sibling.c_str(), RTLD_NOW | RTLD_LOCAL);
            }
        }
    }
    if (h != nullptr) {
        cached_handle = h;
        if (lookup(h)) {
            return api;
        }
        err_out = "libpetit_agent_inproc.so loaded but missing benchmark symbols";
    } else {
        const char* dl_err = dlerror();
        err_out = (dl_err != nullptr) ? std::string(dl_err) : std::string("dlopen libpetit_agent_inproc.so failed");
    }
    return api;
}

jstring to_jstring_safe(JNIEnv* env, const std::string& utf8) {
    if (env == nullptr || env->ExceptionCheck()) {
        return nullptr;
    }
    return env->NewStringUTF(utf8.c_str());
}

} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_com_aliothmoon_maafw_benchmark_OnnxBenchmarkBridge_nativeRunOnnxBenchmark(
    JNIEnv* env,
    jclass /*clazz*/,
    jstring models_dir_j,
    jint threads,
    jint warmup,
    jint runs) {
    if (env == nullptr) {
        return nullptr;
    }
    const int32_t safe_threads = std::clamp(static_cast<int32_t>(threads), 1, 16);
    const int32_t safe_warmup = std::clamp(static_cast<int32_t>(warmup), 0, 100);
    const int32_t safe_runs = std::clamp(static_cast<int32_t>(runs), 1, 200);

    if (models_dir_j == nullptr) {
        return to_jstring_safe(
            env, make_error_json("MODELS_DIR_NULL", "modelsDir must not be null", safe_warmup, safe_runs));
    }

    const char* raw_dir = env->GetStringUTFChars(models_dir_j, nullptr);
    if (raw_dir == nullptr || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return to_jstring_safe(
            env, make_error_json("JNI_STRING_FAILED", "failed to read modelsDir string", safe_warmup, safe_runs));
    }
    std::string models_dir(raw_dir);
    env->ReleaseStringUTFChars(models_dir_j, raw_dir);

    if (models_dir.empty()) {
        return to_jstring_safe(
            env, make_error_json("MODELS_DIR_EMPTY", "modelsDir is empty", safe_warmup, safe_runs));
    }

    std::string resolve_err;
    const InprocBenchmarkApi api = resolve_inproc_benchmark_api(resolve_err);
    if (api.run_fn == nullptr || api.free_fn == nullptr) {
        BENCH_LOGW("ONNX benchmark bridge symbol resolve failed: %s", resolve_err.c_str());
        return to_jstring_safe(
            env, make_error_json("INPROC_LIB_UNAVAILABLE", resolve_err, safe_warmup, safe_runs));
    }

    char* json_buf = api.run_fn(models_dir.c_str(), safe_threads, safe_warmup, safe_runs);
    if (json_buf == nullptr) {
        return to_jstring_safe(
            env, make_error_json("BENCHMARK_NULL_RESULT", "native benchmark returned null", safe_warmup, safe_runs));
    }

    std::string json_copy(json_buf);
    api.free_fn(json_buf);
    return to_jstring_safe(env, json_copy);
}
