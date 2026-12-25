#include <android/log.h>
#include <dlfcn.h>
#include <jni.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#if defined(HAS_MAA_FRAMEWORK_HEADERS)
#include <MaaFramework/Instance/MaaController.h>
#include <MaaFramework/Instance/MaaCustomController.h>
#include <MaaFramework/MaaDef.h>
#include <MaaFramework/Utility/MaaBuffer.h>
#else
extern "C" {
typedef uint8_t MaaBool;
typedef uint64_t MaaSize;
typedef uint64_t MaaControllerFeature;
typedef struct MaaStringBuffer MaaStringBuffer;
typedef struct MaaImageBuffer MaaImageBuffer;
typedef struct MaaController MaaController;
typedef void* MaaImageRawData;
#define MaaControllerFeature_None 0

struct MaaCustomControllerCallbacks {
    MaaBool (*connect)(void* trans_arg);
    MaaBool (*connected)(void* trans_arg);
    MaaBool (*request_uuid)(void* trans_arg, MaaStringBuffer* buffer);
    MaaControllerFeature (*get_features)(void* trans_arg);
    MaaBool (*start_app)(const char* intent, void* trans_arg);
    MaaBool (*stop_app)(const char* intent, void* trans_arg);
    MaaBool (*screencap)(void* trans_arg, MaaImageBuffer* buffer);
    MaaBool (*click)(int32_t x, int32_t y, void* trans_arg);
    MaaBool (*swipe)(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t duration, void* trans_arg);
    MaaBool (*touch_down)(int32_t contact, int32_t x, int32_t y, int32_t pressure, void* trans_arg);
    MaaBool (*touch_move)(int32_t contact, int32_t x, int32_t y, int32_t pressure, void* trans_arg);
    MaaBool (*touch_up)(int32_t contact, void* trans_arg);
    MaaBool (*click_key)(int32_t keycode, void* trans_arg);
    MaaBool (*input_text)(const char* text, void* trans_arg);
    MaaBool (*key_down)(int32_t keycode, void* trans_arg);
    MaaBool (*key_up)(int32_t keycode, void* trans_arg);
    MaaBool (*scroll)(int32_t dx, int32_t dy, void* trans_arg);
    MaaBool (*relative_move)(int32_t dx, int32_t dy, void* trans_arg);
    MaaBool (*shell)(const char* cmd, int64_t timeout, void* trans_arg, MaaStringBuffer* buffer);
    MaaBool (*inactive)(void* trans_arg);
    MaaBool (*get_info)(void* trans_arg, MaaStringBuffer* buffer);
};
}
#endif

namespace {

constexpr const char* kLogTag = "PetitCustomCtrl";
constexpr int32_t kCv8UC3 = 16;  // OpenCV CV_8UC3 = CV_MAKETYPE(CV_8U=0, 3)
// 对齐 bridge_input.cpp：限制单次输入文本字节上限，防止异常大载荷或 Binder 事务超限
constexpr size_t kMaxInputTextBytes = 16 * 1024;

size_t BoundedCStrLen(const char* s, size_t max_len) {
    if (!s) return 0;
    const void* nul = std::memchr(s, '\0', max_len);
    return nul ? static_cast<size_t>(static_cast<const char*>(nul) - s) : max_len;
}

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kLogTag, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, kLogTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kLogTag, __VA_ARGS__)

using FnMaaCustomControllerCreate = MaaController* (*)(MaaCustomControllerCallbacks*, void*);
using FnMaaStringBufferSetEx = MaaBool (*)(MaaStringBuffer*, const char*, MaaSize);
using FnMaaImageBufferSetRawData = MaaBool (*)(MaaImageBuffer*, MaaImageRawData, int32_t, int32_t, int32_t);

struct MaaApiSymbols {
    void* lib_handle = nullptr;
    FnMaaCustomControllerCreate create_custom_controller = nullptr;
    FnMaaStringBufferSetEx string_buffer_set_ex = nullptr;
    FnMaaImageBufferSetRawData image_buffer_set_raw_data = nullptr;

    bool valid() const {
        return create_custom_controller != nullptr &&
               string_buffer_set_ex != nullptr &&
               image_buffer_set_raw_data != nullptr;
    }
};

std::mutex g_api_mutex;
MaaApiSymbols g_api;
JavaVM* g_vm = nullptr;

struct BgrFrameStore {
    std::mutex mutex;
    std::vector<uint8_t> bgr;
    std::vector<uint8_t> scratch;
    // 惰性 RGBA 引用：由 ScreenCaptureSession.heldNativeImage 保活，保证在下一次 NativePushRgbaFrame 或 NativeClearFrame
    // 释放 mutex 之前指针持续有效，从而只在 CbScreencap 消费时执行一次 NEON RGBA->BGR24 转码。
    const uint8_t* deferred_src = nullptr;
    int32_t deferred_width = 0;
    int32_t deferred_height = 0;
    int32_t deferred_row_stride = 0;
    int32_t deferred_pixel_stride = 0;
    bool has_deferred_rgba = false;
    int32_t width = 0;
    int32_t height = 0;
    uint64_t seq = 0;
    int64_t generation = 0;
    int64_t monotonic_ns = -1;
};

int64_t CustomCtrlMonotonicNowNs() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

BgrFrameStore g_frame_store;

struct ControllerContext {
    jobject bridge_ref = nullptr;
    jmethodID mid_connect = nullptr;
    jmethodID mid_connected = nullptr;
    jmethodID mid_request_uuid = nullptr;
    jmethodID mid_start_app = nullptr;
    jmethodID mid_stop_app = nullptr;
    jmethodID mid_click = nullptr;
    jmethodID mid_swipe = nullptr;
    jmethodID mid_touch_down = nullptr;
    jmethodID mid_touch_move = nullptr;
    jmethodID mid_touch_up = nullptr;
    jmethodID mid_click_key = nullptr;
    jmethodID mid_input_text = nullptr;
    jmethodID mid_inactive = nullptr;
    std::atomic<bool> alive{true};
    // seq_cst 与 alive 构成 Dekker 屏障，防止 NativeReleaseControllerContext 在途释放 JNI GlobalRef / Context
    std::atomic<int> callbacks_in_flight{0};
    MaaCustomControllerCallbacks callbacks{};
};

constexpr int kCallbackDrainTimeoutMs = 1000;

class ScopedCallbackGuard {
public:
    explicit ScopedCallbackGuard(ControllerContext* ctx) : ctx_(ctx) {
        if (!ctx_) return;
        ctx_->callbacks_in_flight.fetch_add(1, std::memory_order_seq_cst);
        if (!ctx_->alive.load(std::memory_order_seq_cst)) {
            ctx_->callbacks_in_flight.fetch_sub(1, std::memory_order_seq_cst);
            ctx_ = nullptr;
        }
    }

    ~ScopedCallbackGuard() {
        if (ctx_) {
            ctx_->callbacks_in_flight.fetch_sub(1, std::memory_order_seq_cst);
        }
    }

    ScopedCallbackGuard(const ScopedCallbackGuard&) = delete;
    ScopedCallbackGuard& operator=(const ScopedCallbackGuard&) = delete;

    bool engaged() const { return ctx_ != nullptr; }

private:
    ControllerContext* ctx_ = nullptr;
};

std::mutex g_ctx_mutex;
std::unordered_map<uintptr_t, std::unique_ptr<ControllerContext>> g_contexts;

// 保证 native 回调线程安全拿到 JNIEnv，若由本守卫 Attach 则退出时 Detach
class ScopedJniEnv {
public:
    ScopedJniEnv() {
        if (!g_vm) return;
        const jint rc = g_vm->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (rc == JNI_OK) {
            return;
        }
        if (rc == JNI_EDETACHED) {
            JavaVMAttachArgs args{JNI_VERSION_1_6, "maa-custom-ctrl", nullptr};
            if (g_vm->AttachCurrentThread(&env_, &args) == JNI_OK) {
                attached_ = true;
            } else {
                env_ = nullptr;
            }
        }
    }

    ~ScopedJniEnv() {
        if (attached_ && g_vm) {
            g_vm->DetachCurrentThread();
        }
    }

    JNIEnv* get() const { return env_; }

private:
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

bool ClearJniException(JNIEnv* env, const char* where) {
    if (!env->ExceptionCheck()) return false;
    LOGE("JNI exception inside %s", where);
    env->ExceptionDescribe();
    env->ExceptionClear();
    return true;
}

bool EnsureMaaSymbols() {
    std::lock_guard<std::mutex> lock(g_api_mutex);
    if (g_api.valid()) return true;

    // 优先复用进程内 JNA 已加载的 libMaaFramework.so，避免重复加载
    void* handle = dlopen("libMaaFramework.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!handle) {
        handle = dlopen("libMaaFramework.so", RTLD_NOW | RTLD_GLOBAL);
    }
    if (!handle) {
        LOGE("dlopen(libMaaFramework.so) failed: %s", dlerror());
        return false;
    }
    g_api.lib_handle = handle;
    g_api.create_custom_controller =
        reinterpret_cast<FnMaaCustomControllerCreate>(dlsym(handle, "MaaCustomControllerCreate"));
    g_api.string_buffer_set_ex =
        reinterpret_cast<FnMaaStringBufferSetEx>(dlsym(handle, "MaaStringBufferSetEx"));
    g_api.image_buffer_set_raw_data =
        reinterpret_cast<FnMaaImageBufferSetRawData>(dlsym(handle, "MaaImageBufferSetRawData"));

    if (!g_api.valid()) {
        LOGE("dlsym missing MaaFramework custom controller symbols: %s", dlerror());
        return false;
    }
    return true;
}

void ConvertRgbaToBgr24(
    const uint8_t* __restrict src,
    uint8_t* __restrict dst,
    int32_t width,
    int32_t height,
    int32_t row_stride,
    int32_t pixel_stride) {
    for (int32_t y = 0; y < height; ++y) {
        const uint8_t* s = src + static_cast<size_t>(y) * static_cast<size_t>(row_stride);
        uint8_t* d = dst + static_cast<size_t>(y) * static_cast<size_t>(width) * 3;
        int32_t x = 0;
#if defined(__ARM_NEON)
        if (pixel_stride == 4) {
            for (; x <= width - 16; x += 16) {
                uint8x16x4_t rgba = vld4q_u8(s);
                s += 64;
                uint8x16x3_t bgr;
                bgr.val[0] = rgba.val[2];
                bgr.val[1] = rgba.val[1];
                bgr.val[2] = rgba.val[0];
                vst3q_u8(d, bgr);
                d += 48;
            }
            for (; x <= width - 8; x += 8) {
                uint8x8x4_t rgba = vld4_u8(s);
                s += 32;
                uint8x8x3_t bgr;
                bgr.val[0] = rgba.val[2];
                bgr.val[1] = rgba.val[1];
                bgr.val[2] = rgba.val[0];
                vst3_u8(d, bgr);
                d += 24;
            }
        }
#endif
        for (; x < width; ++x) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            s += pixel_stride;
            d += 3;
        }
    }
}

MaaBool CbConnect(void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_connect);
    return (!ClearJniException(env, "connect") && ok) ? 1 : 0;
}

MaaBool CbConnected(void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_connected);
    return (!ClearJniException(env, "connected") && ok) ? 1 : 0;
}

MaaBool CbRequestUuid(void* trans_arg, MaaStringBuffer* buffer) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    if (!buffer) return 0;
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    auto jstr = static_cast<jstring>(env->CallObjectMethod(ctx->bridge_ref, ctx->mid_request_uuid));
    if (ClearJniException(env, "request_uuid") || !jstr) {
        if (jstr) env->DeleteLocalRef(jstr);
        return 0;
    }
    const char* utf = env->GetStringUTFChars(jstr, nullptr);
    MaaBool ok = 0;
    if (utf) {
        ok = g_api.string_buffer_set_ex(buffer, utf, static_cast<MaaSize>(std::strlen(utf)));
        env->ReleaseStringUTFChars(jstr, utf);
    }
    env->DeleteLocalRef(jstr);
    return ok;
}

MaaControllerFeature CbGetFeatures(void* trans_arg) {
    (void)trans_arg;
    return MaaControllerFeature_None;
}

MaaBool CbStartApp(const char* intent, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    jstring j_intent = env->NewStringUTF(intent ? intent : "");
    if (!j_intent || ClearJniException(env, "start_app/NewStringUTF")) {
        if (j_intent) env->DeleteLocalRef(j_intent);
        return 0;
    }
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_start_app, j_intent);
    env->DeleteLocalRef(j_intent);
    return (!ClearJniException(env, "start_app") && ok) ? 1 : 0;
}

MaaBool CbStopApp(const char* intent, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    jstring j_intent = env->NewStringUTF(intent ? intent : "");
    if (!j_intent || ClearJniException(env, "stop_app/NewStringUTF")) {
        if (j_intent) env->DeleteLocalRef(j_intent);
        return 0;
    }
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_stop_app, j_intent);
    env->DeleteLocalRef(j_intent);
    return (!ClearJniException(env, "stop_app") && ok) ? 1 : 0;
}

MaaBool CbScreencap(void* trans_arg, MaaImageBuffer* buffer) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    if (!buffer) return 0;
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    // 在持有 mutex 期间按需将最新惰性 RGBA 帧转码为 BGR24，确保转码完成前 Kotlin 侧不会 close 对应 Image；
    // 若无新帧到达则直接复用上次已转码的 BGR24 缓存，零重复转码。
    std::lock_guard<std::mutex> lock(g_frame_store.mutex);
    if (g_frame_store.has_deferred_rgba && g_frame_store.deferred_src != nullptr) {
        const size_t dst_size =
            static_cast<size_t>(g_frame_store.deferred_width) *
            static_cast<size_t>(g_frame_store.deferred_height) * 3;
        g_frame_store.bgr.resize(dst_size);
        ConvertRgbaToBgr24(
            g_frame_store.deferred_src,
            g_frame_store.bgr.data(),
            g_frame_store.deferred_width,
            g_frame_store.deferred_height,
            g_frame_store.deferred_row_stride,
            g_frame_store.deferred_pixel_stride);
        g_frame_store.width = g_frame_store.deferred_width;
        g_frame_store.height = g_frame_store.deferred_height;
        g_frame_store.deferred_src = nullptr;
        g_frame_store.has_deferred_rgba = false;
    }
    if (g_frame_store.width <= 0 || g_frame_store.height <= 0 || g_frame_store.bgr.empty()) {
        return 0;
    }
    return g_api.image_buffer_set_raw_data(
        buffer,
        g_frame_store.bgr.data(),
        g_frame_store.width,
        g_frame_store.height,
        kCv8UC3);
}

MaaBool CbClick(int32_t x, int32_t y, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_click, x, y);
    return (!ClearJniException(env, "click") && ok) ? 1 : 0;
}

MaaBool CbSwipe(int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t duration, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_swipe, x1, y1, x2, y2, duration);
    return (!ClearJniException(env, "swipe") && ok) ? 1 : 0;
}

MaaBool CbTouchDown(int32_t contact, int32_t x, int32_t y, int32_t pressure, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_touch_down, contact, x, y, pressure);
    return (!ClearJniException(env, "touch_down") && ok) ? 1 : 0;
}

MaaBool CbTouchMove(int32_t contact, int32_t x, int32_t y, int32_t pressure, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_touch_move, contact, x, y, pressure);
    return (!ClearJniException(env, "touch_move") && ok) ? 1 : 0;
}

MaaBool CbTouchUp(int32_t contact, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_touch_up, contact);
    return (!ClearJniException(env, "touch_up") && ok) ? 1 : 0;
}

MaaBool CbClickKey(int32_t keycode, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_click_key, keycode);
    return (!ClearJniException(env, "click_key") && ok) ? 1 : 0;
}

// 按原始 UTF-8 字节交给 Java 侧解码：JNI NewStringUTF 仅接受 Modified UTF-8，
// 遇到 4 字节 UTF-8（如 emoji / 扩展汉字）在 ART CheckJNI 下会直接触发 abort（参照 bridge_input.cpp）。
MaaBool CbInputText(const char* text, void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 0;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 0;
    const char* safe_text = text ? text : "";
    const size_t len = BoundedCStrLen(safe_text, kMaxInputTextBytes + 1);
    if (len > kMaxInputTextBytes) {
        LOGE("CbInputText: text longer than %zu bytes, rejected", kMaxInputTextBytes);
        return 0;
    }
    jbyteArray bytes = env->NewByteArray(static_cast<jsize>(len));
    if (!bytes || ClearJniException(env, "input_text/NewByteArray")) {
        if (bytes) env->DeleteLocalRef(bytes);
        return 0;
    }
    if (len > 0) {
        env->SetByteArrayRegion(
            bytes,
            0,
            static_cast<jsize>(len),
            reinterpret_cast<const jbyte*>(safe_text));
        if (ClearJniException(env, "input_text/SetByteArrayRegion")) {
            env->DeleteLocalRef(bytes);
            return 0;
        }
    }
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_input_text, bytes);
    env->DeleteLocalRef(bytes);
    return (!ClearJniException(env, "input_text") && ok) ? 1 : 0;
}

MaaBool CbUnsupportedKey(int32_t, void*) {
    return 0;
}

MaaBool CbUnsupportedDelta(int32_t, int32_t, void*) {
    return 0;
}

MaaBool CbUnsupportedShell(const char*, int64_t, void*, MaaStringBuffer*) {
    return 0;
}

MaaBool CbInactive(void* trans_arg) {
    auto* ctx = static_cast<ControllerContext*>(trans_arg);
    ScopedCallbackGuard guard(ctx);
    if (!guard.engaged()) return 1;
    ScopedJniEnv jni;
    JNIEnv* env = jni.get();
    if (!env) return 1;
    const jboolean ok = env->CallBooleanMethod(ctx->bridge_ref, ctx->mid_inactive);
    return (!ClearJniException(env, "inactive") && ok) ? 1 : 0;
}

MaaBool CbGetInfo(void*, MaaStringBuffer* buffer) {
    if (!buffer || !g_api.string_buffer_set_ex) return 0;
    int64_t generation = 0;
    int64_t monotonic_ns = -1;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(g_frame_store.mutex);
        generation = g_frame_store.generation;
        monotonic_ns = g_frame_store.monotonic_ns;
        seq = g_frame_store.seq;
    }
    char info[256];
    const int len = std::snprintf(
        info, sizeof(info),
        "{\"type\":\"android_accessibility\",\"capture\":\"media_projection\","
        "\"frame_stamp_v\":1,\"generation\":%lld,\"monotonic_ns\":%lld,\"frame_seq\":%llu}",
        static_cast<long long>(generation),
        static_cast<long long>(monotonic_ns),
        static_cast<unsigned long long>(seq));
    if (len <= 0 || static_cast<size_t>(len) >= sizeof(info)) return 0;
    return g_api.string_buffer_set_ex(buffer, info, static_cast<MaaSize>(len));
}

jboolean NativePushRgbaFrame(
    JNIEnv* env,
    jclass,
    jobject direct_buffer,
    jint width,
    jint height,
    jint row_stride,
    jint pixel_stride) {
    if (!direct_buffer || width <= 0 || height <= 0 || row_stride <= 0 || pixel_stride < 3) {
        return JNI_FALSE;
    }
    auto* src = static_cast<const uint8_t*>(env->GetDirectBufferAddress(direct_buffer));
    const jlong capacity = env->GetDirectBufferCapacity(direct_buffer);
    // ARM64 NEON pixel_stride==4 分支使用 vld4q_u8/vld4_u8 读取完整 4 字节（含 Alpha），尾像素需校验满 4 字节。
    const size_t tail_bytes = (pixel_stride == 4) ? 4u : 3u;
    const size_t min_bytes =
        static_cast<size_t>(height - 1) * static_cast<size_t>(row_stride) +
        static_cast<size_t>(width - 1) * static_cast<size_t>(pixel_stride) + tail_bytes;
    if (!src || capacity < 0 || static_cast<size_t>(capacity) < min_bytes) {
        LOGW("Invalid RGBA buffer capacity=%lld expected>=%zu", static_cast<long long>(capacity), min_bytes);
        return JNI_FALSE;
    }

    // 仅记录最新 DirectByteBuffer 指针与帧元数据（零像素读写/零 NEON 转码），
    // 待 CbScreencap 真正取帧时再按需转码；mutex 同步保证旧 Image 只有在途 CbScreencap 结束后才被关闭。
    std::lock_guard<std::mutex> lock(g_frame_store.mutex);
    g_frame_store.deferred_src = src;
    g_frame_store.deferred_width = width;
    g_frame_store.deferred_height = height;
    g_frame_store.deferred_row_stride = row_stride;
    g_frame_store.deferred_pixel_stride = pixel_stride;
    g_frame_store.has_deferred_rgba = true;
    g_frame_store.width = width;
    g_frame_store.height = height;
    g_frame_store.seq += 1;
    g_frame_store.monotonic_ns = CustomCtrlMonotonicNowNs();
    return JNI_TRUE;
}

void NativePushBgrFrame(JNIEnv* env, jclass, jbyteArray bgr_array, jint width, jint height) {
    if (!bgr_array || width <= 0 || height <= 0) return;
    const jsize len = env->GetArrayLength(bgr_array);
    const size_t expected = static_cast<size_t>(width) * static_cast<size_t>(height) * 3;
    if (len < 0 || static_cast<size_t>(len) < expected) return;

    std::vector<uint8_t> local_bgr;
    {
        std::lock_guard<std::mutex> lock(g_frame_store.mutex);
        local_bgr.swap(g_frame_store.scratch);
    }
    local_bgr.resize(expected);
    env->GetByteArrayRegion(bgr_array, 0, static_cast<jsize>(expected), reinterpret_cast<jbyte*>(local_bgr.data()));
    if (ClearJniException(env, "nativePushBgrFrame")) return;

    std::lock_guard<std::mutex> lock(g_frame_store.mutex);
    g_frame_store.deferred_src = nullptr;
    g_frame_store.deferred_width = 0;
    g_frame_store.deferred_height = 0;
    g_frame_store.deferred_row_stride = 0;
    g_frame_store.deferred_pixel_stride = 0;
    g_frame_store.has_deferred_rgba = false;
    g_frame_store.bgr.swap(local_bgr);
    g_frame_store.scratch.swap(local_bgr);
    g_frame_store.width = width;
    g_frame_store.height = height;
    g_frame_store.seq += 1;
    g_frame_store.monotonic_ns = CustomCtrlMonotonicNowNs();
}

void NativeClearFrame(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lock(g_frame_store.mutex);
    g_frame_store.deferred_src = nullptr;
    g_frame_store.deferred_width = 0;
    g_frame_store.deferred_height = 0;
    g_frame_store.deferred_row_stride = 0;
    g_frame_store.deferred_pixel_stride = 0;
    g_frame_store.has_deferred_rgba = false;
    std::vector<uint8_t>().swap(g_frame_store.bgr);
    std::vector<uint8_t>().swap(g_frame_store.scratch);
    g_frame_store.width = 0;
    g_frame_store.height = 0;
    g_frame_store.seq = 0;
    g_frame_store.generation += 1;
    g_frame_store.monotonic_ns = -1;
}

jlong NativeCreateController(JNIEnv* env, jclass, jobject bridge_obj) {
    if (!bridge_obj) return 0;
    if (!EnsureMaaSymbols()) return 0;

    jclass cls = env->GetObjectClass(bridge_obj);
    if (!cls) return 0;

    auto ctx = std::make_unique<ControllerContext>();
    ctx->mid_connect = env->GetMethodID(cls, "connect", "()Z");
    ctx->mid_connected = env->GetMethodID(cls, "connected", "()Z");
    ctx->mid_request_uuid = env->GetMethodID(cls, "requestUuid", "()Ljava/lang/String;");
    ctx->mid_start_app = env->GetMethodID(cls, "startApp", "(Ljava/lang/String;)Z");
    ctx->mid_stop_app = env->GetMethodID(cls, "stopApp", "(Ljava/lang/String;)Z");
    ctx->mid_click = env->GetMethodID(cls, "click", "(II)Z");
    ctx->mid_swipe = env->GetMethodID(cls, "swipe", "(IIIII)Z");
    ctx->mid_touch_down = env->GetMethodID(cls, "touchDown", "(IIII)Z");
    ctx->mid_touch_move = env->GetMethodID(cls, "touchMove", "(IIII)Z");
    ctx->mid_touch_up = env->GetMethodID(cls, "touchUp", "(I)Z");
    ctx->mid_click_key = env->GetMethodID(cls, "clickKey", "(I)Z");
    ctx->mid_input_text = env->GetMethodID(cls, "inputText", "([B)Z");
    ctx->mid_inactive = env->GetMethodID(cls, "inactive", "()Z");
    env->DeleteLocalRef(cls);

    if (ClearJniException(env, "GetMethodID") ||
        !ctx->mid_connect || !ctx->mid_connected || !ctx->mid_request_uuid ||
        !ctx->mid_start_app || !ctx->mid_stop_app || !ctx->mid_click ||
        !ctx->mid_swipe || !ctx->mid_touch_down || !ctx->mid_touch_move ||
        !ctx->mid_touch_up || !ctx->mid_click_key || !ctx->mid_input_text ||
        !ctx->mid_inactive) {
        LOGE("Missing required JNI callback method on AccessibilityControllerBridge");
        return 0;
    }

    ctx->bridge_ref = env->NewGlobalRef(bridge_obj);
    if (!ctx->bridge_ref) return 0;

    ctx->callbacks.connect = CbConnect;
    ctx->callbacks.connected = CbConnected;
    ctx->callbacks.request_uuid = CbRequestUuid;
    ctx->callbacks.get_features = CbGetFeatures;
    ctx->callbacks.start_app = CbStartApp;
    ctx->callbacks.stop_app = CbStopApp;
    ctx->callbacks.screencap = CbScreencap;
    ctx->callbacks.click = CbClick;
    ctx->callbacks.swipe = CbSwipe;
    ctx->callbacks.touch_down = CbTouchDown;
    ctx->callbacks.touch_move = CbTouchMove;
    ctx->callbacks.touch_up = CbTouchUp;
    ctx->callbacks.click_key = CbClickKey;
    ctx->callbacks.input_text = CbInputText;
    ctx->callbacks.key_down = CbUnsupportedKey;
    ctx->callbacks.key_up = CbUnsupportedKey;
    ctx->callbacks.scroll = CbUnsupportedDelta;
    ctx->callbacks.relative_move = CbUnsupportedDelta;
    ctx->callbacks.shell = CbUnsupportedShell;
    ctx->callbacks.inactive = CbInactive;
    ctx->callbacks.get_info = CbGetInfo;

    MaaController* ctrl = g_api.create_custom_controller(&ctx->callbacks, ctx.get());
    if (!ctrl) {
        LOGE("MaaCustomControllerCreate returned nullptr");
        env->DeleteGlobalRef(ctx->bridge_ref);
        return 0;
    }

    const auto key = reinterpret_cast<uintptr_t>(ctrl);
    {
        std::lock_guard<std::mutex> lock(g_ctx_mutex);
        g_contexts[key] = std::move(ctx);
    }
    LOGI("Created MaaCustomController handle=%p", ctrl);
    return static_cast<jlong>(key);
}

void NativeReleaseControllerContext(JNIEnv* env, jclass, jlong controller_handle) {
    if (controller_handle == 0) return;
    std::unique_ptr<ControllerContext> removed;
    {
        std::lock_guard<std::mutex> lock(g_ctx_mutex);
        const auto it = g_contexts.find(static_cast<uintptr_t>(controller_handle));
        if (it != g_contexts.end()) {
            it->second->alive.store(false, std::memory_order_seq_cst);
            removed = std::move(it->second);
            g_contexts.erase(it);
        }
    }
    if (!removed) return;

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kCallbackDrainTimeoutMs);
    while (removed->callbacks_in_flight.load(std::memory_order_seq_cst) != 0) {
        if (std::chrono::steady_clock::now() >= deadline) {
            LOGE("NativeReleaseControllerContext: %d callback(s) still in flight after %dms, isolating context to prevent UAF",
                 removed->callbacks_in_flight.load(std::memory_order_seq_cst), kCallbackDrainTimeoutMs);
            (void)removed.release();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (removed->bridge_ref) {
        env->DeleteGlobalRef(removed->bridge_ref);
        removed->bridge_ref = nullptr;
    }
}

constexpr const char* kNativeClass = "com/aliothmoon/maafw/accessibility/CustomControllerNative";

JNINativeMethod gMethods[] = {
    {"nativePushRgbaFrame", "(Ljava/nio/ByteBuffer;IIII)Z", reinterpret_cast<void*>(NativePushRgbaFrame)},
    {"nativePushBgrFrame", "([BII)V", reinterpret_cast<void*>(NativePushBgrFrame)},
    {"nativeClearFrame", "()V", reinterpret_cast<void*>(NativeClearFrame)},
    {"nativeCreateController", "(Lcom/aliothmoon/maafw/accessibility/AccessibilityControllerBridge;)J",
     reinterpret_cast<void*>(NativeCreateController)},
    {"nativeReleaseControllerContext", "(J)V", reinterpret_cast<void*>(NativeReleaseControllerContext)},
};

}  // namespace

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    g_vm = vm;
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }
    jclass cls = env->FindClass(kNativeClass);
    if (!cls) {
        ClearJniException(env, "FindClass(CustomControllerNative)");
        return JNI_ERR;
    }
    if (env->RegisterNatives(cls, gMethods, static_cast<jint>(sizeof(gMethods) / sizeof(gMethods[0]))) < 0) {
        ClearJniException(env, "RegisterNatives(CustomControllerNative)");
        env->DeleteLocalRef(cls);
        return JNI_ERR;
    }
    env->DeleteLocalRef(cls);
    return JNI_VERSION_1_6;
}
