#include "bridge_capture.h"
#include "bridge_frame_buffer.h"
#include "bridge_input.h"
#include "bridge_internal.h"
#include "bridge_preview.h"

static jstring ping(JNIEnv *env, jclass clazz) {
    (void) clazz;
    return env->NewStringUTF("LibBridge");
}

static jobject nativeGetFrameBufferBitmap(JNIEnv *env, jclass clazz) {
    (void) clazz;
    return CreateFrameBufferBitmap(env);
}

static void nativeSetPreviewSurface(JNIEnv *env, jclass clazz, jobject jSurface) {
    (void) clazz;
    SetPreviewSurface(env, jSurface);
}

static void nativeSetPreviewMinIntervalMs(JNIEnv *env, jclass clazz, jint intervalMs) {
    (void) env;
    (void) clazz;
    SetPreviewMinIntervalMs(static_cast<int32_t>(intervalMs));
}

static void nativeShutdownPreview(JNIEnv *env, jclass clazz) {
    (void) clazz;
    ShutdownPreview(env);
}

static jobject nativeSetupNativeCapturer(JNIEnv *env, jclass clazz, jint width, jint height) {
    (void) clazz;
    return SetupNativeCapturer(env, width, height);
}

static void nativeReleaseNativeCapturer(JNIEnv *env, jclass clazz) {
    (void) env;
    (void) clazz;
    ReleaseNativeCapturer();
}

static jlong nativeGetFrameCount(JNIEnv *env, jclass clazz) {
    (void) env;
    (void) clazz;
    return static_cast<jlong>(GetFrameCount());
}

static jboolean nativeBlankFrame(JNIEnv *env, jclass clazz, jlong expectedFrameCount) {
    (void) env;
    (void) clazz;
    const auto expected = static_cast<int64_t>(expectedFrameCount);
    if (!BlankFrame(expected)) {
        return JNI_FALSE;
    }
    BlankPreview(expected);
    return JNI_TRUE;
}

static jstring nativeDescribeReleaseStage(JNIEnv *env, jclass clazz) {
    (void) clazz;
    return env->NewStringUTF(DescribeReleaseStage().c_str());
}

static jlongArray nativeGetFrameHealthMetrics(JNIEnv *env, jclass clazz) {
    (void) clazz;
    int64_t metrics[12] = {0};
    FillFrameHealthMetrics12(metrics);
    jlongArray arr = env->NewLongArray(12);
    if (!arr) {
        return nullptr;
    }
    static_assert(sizeof(jlong) == sizeof(int64_t), "jlong must match int64_t");
    env->SetLongArrayRegion(arr, 0, 12, reinterpret_cast<const jlong *>(metrics));
    return arr;
}

static void nativeSetCaptureDisplayGeneration(JNIEnv *env, jclass clazz, jlong generation) {
    (void) env;
    (void) clazz;
    SetCaptureDisplayGeneration(static_cast<int64_t>(generation));
}

static void nativeSetBgrConsumerActive(JNIEnv *env, jclass clazz, jboolean active) {
    (void) env;
    (void) clazz;
    SetBgrConsumerActive(active == JNI_TRUE);
}

static void nativeSetPreviewTelemetryDebugEnabled(JNIEnv *env, jclass clazz, jboolean enabled) {
    (void) env;
    (void) clazz;
    SetPreviewTelemetryDebugEnabled(enabled == JNI_TRUE);
}

static jstring nativeExportPreviewTelemetrySummaryJson(JNIEnv *env, jclass clazz) {
    (void) clazz;
    return env->NewStringUTF(ExportPreviewTelemetrySummaryJson().c_str());
}

static void nativeResetPreviewTelemetry(JNIEnv *env, jclass clazz) {
    (void) env;
    (void) clazz;
    ResetPreviewTelemetry();
}

static void nativeSetPreviewPacingDebugEnabled(JNIEnv *env, jclass clazz, jboolean enabled) {
    (void) env;
    (void) clazz;
    SetPreviewPacingDebugEnabled(enabled == JNI_TRUE);
}

static void nativeNotifyPreviewTouchActive(JNIEnv *env, jclass clazz, jboolean active) {
    (void) env;
    (void) clazz;
    NotifyPreviewTouchActive(active == JNI_TRUE);
}

static void nativeSetPreviewDisplayRefreshRateHz(JNIEnv *env, jclass clazz, jfloat refreshHz) {
    (void) env;
    (void) clazz;
    SetPreviewDisplayRefreshRateHz(static_cast<float>(refreshHz));
}

static void nativeSetPreviewSmoothnessMode(JNIEnv *env, jclass clazz, jint mode) {
    (void) env;
    (void) clazz;
    SetPreviewSmoothnessMode(static_cast<int32_t>(mode));
}

static void nativeSetPreviewGuardState(JNIEnv *env, jclass clazz,
                                       jboolean thermalThrottle,
                                       jboolean thermalCritical,
                                       jboolean pipOrHidden,
                                       jboolean staleGuardBlocked) {
    (void) env;
    (void) clazz;
    SetPreviewGuardState(
            thermalThrottle == JNI_TRUE,
            thermalCritical == JNI_TRUE,
            pipOrHidden == JNI_TRUE,
            staleGuardBlocked == JNI_TRUE);
}

static jstring nativeGetPreviewStatusJson(JNIEnv *env, jclass clazz) {
    (void) clazz;
    return env->NewStringUTF(GetPreviewStatusJson().c_str());
}

static JNINativeMethod gMethods[] = {
        {"ping",                        "()Ljava/lang/String;",        reinterpret_cast<void *>(ping)},
        {"setupNativeCapturer",         "(II)Landroid/view/Surface;",  reinterpret_cast<void *>(nativeSetupNativeCapturer)},
        {"releaseNativeCapturer",       "()V",                         reinterpret_cast<void *>(nativeReleaseNativeCapturer)},
        {"setPreviewSurface",           "(Ljava/lang/Object;)V",       reinterpret_cast<void *>(nativeSetPreviewSurface)},
        {"shutdownPreview",             "()V",                         reinterpret_cast<void *>(nativeShutdownPreview)},
        {"getFrameBufferBitmap",        "()Landroid/graphics/Bitmap;", reinterpret_cast<void *>(nativeGetFrameBufferBitmap)},
        {"getFrameCount",               "()J",                         reinterpret_cast<void *>(nativeGetFrameCount)},
        {"blankFrame",                  "(J)Z",                        reinterpret_cast<void *>(nativeBlankFrame)},
        {"describeReleaseStage",        "()Ljava/lang/String;",        reinterpret_cast<void *>(nativeDescribeReleaseStage)},
        {"getFrameHealthMetrics",       "()[J",                        reinterpret_cast<void *>(nativeGetFrameHealthMetrics)},
        {"setCaptureDisplayGeneration", "(J)V",                        reinterpret_cast<void *>(nativeSetCaptureDisplayGeneration)},
        {"nativeSetBgrConsumerActive",  "(Z)V",                        reinterpret_cast<void *>(nativeSetBgrConsumerActive)},
};

// Registered individually so pairing a newer libbridge.so with an older Java class
// never fails JNI_OnLoad for core capture/preview methods.
static JNINativeMethod gOptionalPreviewMethods[] = {
        {"nativeSetPreviewTelemetryDebugEnabled",   "(Z)V",                  reinterpret_cast<void *>(nativeSetPreviewTelemetryDebugEnabled)},
        {"nativeExportPreviewTelemetrySummaryJson", "()Ljava/lang/String;",  reinterpret_cast<void *>(nativeExportPreviewTelemetrySummaryJson)},
        {"nativeResetPreviewTelemetry",             "()V",                   reinterpret_cast<void *>(nativeResetPreviewTelemetry)},
        {"nativeSetPreviewPacingDebugEnabled",      "(Z)V",                  reinterpret_cast<void *>(nativeSetPreviewPacingDebugEnabled)},
        {"nativeNotifyPreviewTouchActive",          "(Z)V",                  reinterpret_cast<void *>(nativeNotifyPreviewTouchActive)},
        {"nativeSetPreviewDisplayRefreshRateHz",    "(F)V",                  reinterpret_cast<void *>(nativeSetPreviewDisplayRefreshRateHz)},
        {"nativeSetPreviewSmoothnessMode",          "(I)V",                  reinterpret_cast<void *>(nativeSetPreviewSmoothnessMode)},
        {"nativeSetPreviewGuardState",              "(ZZZZ)V",               reinterpret_cast<void *>(nativeSetPreviewGuardState)},
        {"nativeGetPreviewStatusJson",              "()Ljava/lang/String;",  reinterpret_cast<void *>(nativeGetPreviewStatusJson)},
        {"nativeSetPreviewMinIntervalMs",           "(I)V",                  reinterpret_cast<void *>(nativeSetPreviewMinIntervalMs)},
};

static void RegisterOptionalNatives(JNIEnv *env, jclass clazz, const JNINativeMethod *methods, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (env->RegisterNatives(clazz, &methods[i], 1) < 0) {
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            LOGW("Optional native method unavailable on Java side: %s%s",
                 methods[i].name, methods[i].signature);
        }
    }
}

static constexpr char kNativeBridgeClass[] = "com/aliothmoon/maafw/bridge/NativeBridgeLib";
static constexpr char kDriverClass[] = "com/aliothmoon/maafw/bridge/DriverClass";

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void) reserved;

    JNIEnv *env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }

    jclass nativeLibClass = env->FindClass(kNativeBridgeClass);
    if (!nativeLibClass) {
        CheckJNIException(env, "FindClass(NativeBridgeLib)");
        return JNI_ERR;
    }

    if (env->RegisterNatives(
            nativeLibClass, gMethods,
            static_cast<jint>(sizeof(gMethods) / sizeof(gMethods[0]))) < 0) {
        CheckJNIException(env, "RegisterNatives(NativeBridgeLib)");
        env->DeleteLocalRef(nativeLibClass);
        return JNI_ERR;
    }
    RegisterOptionalNatives(
            env, nativeLibClass, gOptionalPreviewMethods,
            sizeof(gOptionalPreviewMethods) / sizeof(gOptionalPreviewMethods[0]));
    env->DeleteLocalRef(nativeLibClass);

    if (!InitInputBridge(vm, env, kDriverClass)) {
        return JNI_ERR;
    }

    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL JNI_OnUnload(JavaVM *vm, void *reserved) {
    (void) reserved;

    JNIEnv *env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) == JNI_OK && env) {
        ShutdownPreview(env);
        ReleaseInputBridge(env);
    }
}
