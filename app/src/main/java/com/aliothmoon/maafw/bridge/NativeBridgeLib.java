package com.aliothmoon.maafw.bridge;

import android.graphics.Bitmap;
import android.view.Surface;

import com.aliothmoon.maafw.third.Ln;

import dalvik.annotation.optimization.FastNative;

public class NativeBridgeLib {
    public static boolean LOADED;

    static {
        try {
            System.loadLibrary("bridge");
            LOADED = true;
        } catch (Throwable e) {
            LOADED = false;
            Ln.e("NativeBridgeLib static initializer: ", e);
        }
    }

    // for test
    @FastNative
    public static native String ping();

    public static native Surface setupNativeCapturer(int width, int height);

    public static native void releaseNativeCapturer();

    // 不能 FastNative：destroy 收尾持锁 join 时，等锁的 binder 线程会拖住 GC
    public static native void setPreviewSurface(Object surface);

    /** 停渲染线程并断开预览 Surface，会阻塞到线程退出；进程退出前调，否则这块 Surface 下一个特权进程接不上 */
    public static native void shutdownPreview();

    /** 帧缓冲为空返回 null */
    public static native Bitmap getFrameBufferBitmap();

    @FastNative
    public static native long getFrameCount();

    /**
     * 把帧缓冲换成黑帧并把预览画黑，换了才返回 true；已经是黑帧、或 expectedFrameCount 之后又来过新帧时不动
     * 不计入 {@link #getFrameCount()}
     */
    public static native boolean blankFrame(long expectedFrameCount);

    /** 采集收尾停在哪一步，没在收尾返回空串 */
    public static native String describeReleaseStage();

    /**
     * 同锁快照 12 项原生帧健康指标（与 D-01 / bridge_frame_buffer.h 协议对齐）：
     * [0]=producedFrameSeq, [1]=lastNewFrameMs, [2]=frameAgeMs(-1 表示无新帧), [3]=bufferReadCount,
     * [4]=displayGeneration, [5]=width, [6]=height, [7]=lumaMin, [8]=lumaMax, [9]=lumaMean,
     * [10]=flagsBitmask(bit0=solidWhite,bit1=solidBlack,bit2=blankSeeded), [11]=contentHash
     */
    public static native long[] getFrameHealthMetrics();

    /** 通知原生采集与帧缓冲切换 displayGeneration，同步作废旧代次缓存帧。 */
    public static native void setCaptureDisplayGeneration(long generation);

    // 与原生层 g_bgr_consumer_active 默认 false（Pull-on-Demand 惰性兑现）对齐；未加载或旧版 .so 缺失符号时于调用侧回退为 true
    private static volatile boolean bgrConsumerActive = false;
    private static volatile boolean bgrConsumerNativeUnavailable = false;

    interface BgrConsumerBridge {
        void setActive(boolean active);
    }

    private static final BgrConsumerBridge DEFAULT_BGR_CONSUMER_BRIDGE =
            NativeBridgeLib::nativeSetBgrConsumerActive;

    private static volatile BgrConsumerBridge bgrConsumerBridge = DEFAULT_BGR_CONSUMER_BRIDGE;

    private static native void nativeSetBgrConsumerActive(boolean active);

    /**
     * 控制原生采集回调是否每帧同步执行 CPU RGBA→BGR24 转码。
     * false 表示纯手动预览空闲态（跳过每帧 CPU 转码，保留帧计数与最新帧惰性兑现）；
     * 旧版 libbridge.so 缺失该符号或未加载原生库时，捕获 UnsatisfiedLinkError 并回退为安全默认态 true。
     */
    public static void setBgrConsumerActive(boolean active) {
        BgrConsumerBridge bridge = bgrConsumerBridge;
        boolean usingDefault = (bridge == DEFAULT_BGR_CONSUMER_BRIDGE);
        if ((usingDefault && !LOADED) || bgrConsumerNativeUnavailable) {
            bgrConsumerActive = true;
            return;
        }
        try {
            bridge.setActive(active);
            bgrConsumerActive = active;
        } catch (UnsatisfiedLinkError e) {
            bgrConsumerNativeUnavailable = true;
            bgrConsumerActive = true;
            Ln.w("NativeBridgeLib.setBgrConsumerActive unavailable, fallback to active=true", e);
        }
    }

    /** 返回当前生效的 BGR24 消费者状态（未加载或旧 .so 兜底回退时恒为 true）。 */
    public static boolean isBgrConsumerActive() {
        return bgrConsumerActive;
    }

    // 仅供同包单测注入桩，避免使用 mockkStatic
    static void setBgrConsumerBridgeForTest(BgrConsumerBridge bridge) {
        bgrConsumerBridge = (bridge != null) ? bridge : DEFAULT_BGR_CONSUMER_BRIDGE;
        bgrConsumerNativeUnavailable = false;
        bgrConsumerActive = false;
    }

    // Default-OFF controls for P0 preview observation and P1-P4 smoothness/interpolation.
    // All entrypoints catch UnsatisfiedLinkError so newer Java paired with older libbridge.so stays passthrough OFF.
    public static final int PREVIEW_MODE_OFF = 0;
    public static final int PREVIEW_MODE_REAL_FRAME_PACING = 1;
    public static final int PREVIEW_MODE_TRANSPARENT_COPY = 2;
    public static final int PREVIEW_MODE_OPTICAL_FLOW_60FPS = 3;
    public static final int PREVIEW_MODE_OPTICAL_FLOW_120FPS = 4;

    private static volatile boolean previewTelemetryDebugEnabled = false;
    private static volatile boolean previewPacingDebugEnabled = false;
    private static volatile int previewSmoothnessMode = PREVIEW_MODE_OFF;
    private static volatile boolean previewDebugNativeUnavailable = false;

    interface PreviewDebugBridge {
        void setTelemetryEnabled(boolean enabled);

        String exportTelemetrySummaryJson();

        void resetTelemetry();

        void setPacingEnabled(boolean enabled);

        void notifyTouchActive(boolean active);

        void setDisplayRefreshRateHz(float refreshHz);

        default void setSmoothnessMode(int mode) {
            setPacingEnabled(mode != PREVIEW_MODE_OFF);
        }

        default void setGuardState(
                boolean thermalThrottle,
                boolean thermalCritical,
                boolean pipOrHidden,
                boolean staleGuardBlocked) {
        }

        default String getStatusJson() {
            return "";
        }

        default void setMinIntervalMs(int intervalMs) {
        }
    }

    private static final PreviewDebugBridge DEFAULT_PREVIEW_DEBUG_BRIDGE = new PreviewDebugBridge() {
        @Override
        public void setTelemetryEnabled(boolean enabled) {
            nativeSetPreviewTelemetryDebugEnabled(enabled);
        }

        @Override
        public String exportTelemetrySummaryJson() {
            return nativeExportPreviewTelemetrySummaryJson();
        }

        @Override
        public void resetTelemetry() {
            nativeResetPreviewTelemetry();
        }

        @Override
        public void setPacingEnabled(boolean enabled) {
            nativeSetPreviewPacingDebugEnabled(enabled);
        }

        @Override
        public void notifyTouchActive(boolean active) {
            nativeNotifyPreviewTouchActive(active);
        }

        @Override
        public void setDisplayRefreshRateHz(float refreshHz) {
            nativeSetPreviewDisplayRefreshRateHz(refreshHz);
        }

        @Override
        public void setSmoothnessMode(int mode) {
            nativeSetPreviewSmoothnessMode(mode);
        }

        @Override
        public void setGuardState(
                boolean thermalThrottle,
                boolean thermalCritical,
                boolean pipOrHidden,
                boolean staleGuardBlocked) {
            nativeSetPreviewGuardState(thermalThrottle, thermalCritical, pipOrHidden, staleGuardBlocked);
        }

        @Override
        public String getStatusJson() {
            return nativeGetPreviewStatusJson();
        }

        @Override
        public void setMinIntervalMs(int intervalMs) {
            nativeSetPreviewMinIntervalMs(intervalMs);
        }
    };

    private static volatile PreviewDebugBridge previewDebugBridge = DEFAULT_PREVIEW_DEBUG_BRIDGE;

    private static native void nativeSetPreviewTelemetryDebugEnabled(boolean enabled);

    private static native String nativeExportPreviewTelemetrySummaryJson();

    private static native void nativeResetPreviewTelemetry();

    private static native void nativeSetPreviewPacingDebugEnabled(boolean enabled);

    private static native void nativeNotifyPreviewTouchActive(boolean active);

    private static native void nativeSetPreviewDisplayRefreshRateHz(float refreshHz);

    private static native void nativeSetPreviewSmoothnessMode(int mode);

    private static native void nativeSetPreviewGuardState(
            boolean thermalThrottle,
            boolean thermalCritical,
            boolean pipOrHidden,
            boolean staleGuardBlocked);

    private static native String nativeGetPreviewStatusJson();

    private static native void nativeSetPreviewMinIntervalMs(int intervalMs);

    private static boolean isPreviewDebugBridgeAvailable(PreviewDebugBridge bridge) {
        boolean usingDefault = (bridge == DEFAULT_PREVIEW_DEBUG_BRIDGE);
        return !(usingDefault && !LOADED) && !previewDebugNativeUnavailable;
    }

    private static void markPreviewDebugUnavailable(String op, UnsatisfiedLinkError error) {
        previewDebugNativeUnavailable = true;
        previewTelemetryDebugEnabled = false;
        previewPacingDebugEnabled = false;
        previewSmoothnessMode = PREVIEW_MODE_OFF;
        Ln.w("NativeBridgeLib." + op + " unavailable, keeping preview debug controls OFF", error);
    }

    public static void setPreviewTelemetryDebugEnabled(boolean enabled) {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            previewTelemetryDebugEnabled = false;
            return;
        }
        try {
            bridge.setTelemetryEnabled(enabled);
            previewTelemetryDebugEnabled = enabled;
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("setPreviewTelemetryDebugEnabled", e);
        }
    }

    public static boolean isPreviewTelemetryDebugEnabled() {
        return previewTelemetryDebugEnabled;
    }

    public static String exportPreviewTelemetrySummaryJson() {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            return "";
        }
        try {
            String summary = bridge.exportTelemetrySummaryJson();
            return summary != null ? summary : "";
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("exportPreviewTelemetrySummaryJson", e);
            return "";
        }
    }

    public static void resetPreviewTelemetry() {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            return;
        }
        try {
            bridge.resetTelemetry();
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("resetPreviewTelemetry", e);
        }
    }

    public static void setPreviewPacingDebugEnabled(boolean enabled) {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            previewPacingDebugEnabled = false;
            previewSmoothnessMode = PREVIEW_MODE_OFF;
            return;
        }
        try {
            bridge.setPacingEnabled(enabled);
            previewPacingDebugEnabled = enabled;
            previewSmoothnessMode = enabled ? PREVIEW_MODE_REAL_FRAME_PACING : PREVIEW_MODE_OFF;
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("setPreviewPacingDebugEnabled", e);
        }
    }

    public static boolean isPreviewPacingDebugEnabled() {
        return previewPacingDebugEnabled;
    }

    public static void setPreviewSmoothnessMode(int mode) {
        int clamped = (mode >= PREVIEW_MODE_OFF && mode <= PREVIEW_MODE_OPTICAL_FLOW_120FPS)
                ? mode
                : PREVIEW_MODE_OFF;
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            previewSmoothnessMode = PREVIEW_MODE_OFF;
            previewPacingDebugEnabled = false;
            return;
        }
        try {
            bridge.setSmoothnessMode(clamped);
            previewSmoothnessMode = clamped;
            previewPacingDebugEnabled = (clamped != PREVIEW_MODE_OFF);
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("setPreviewSmoothnessMode", e);
        }
    }

    public static int getPreviewSmoothnessMode() {
        return previewSmoothnessMode;
    }

    public static void setPreviewGuardState(
            boolean thermalThrottle,
            boolean thermalCritical,
            boolean pipOrHidden,
            boolean staleGuardBlocked) {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            return;
        }
        try {
            bridge.setGuardState(thermalThrottle, thermalCritical, pipOrHidden, staleGuardBlocked);
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("setPreviewGuardState", e);
        }
    }

    public static String getPreviewStatusJson() {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            return "";
        }
        try {
            String status = bridge.getStatusJson();
            return status != null ? status : "";
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("getPreviewStatusJson", e);
            return "";
        }
    }

    public static void notifyPreviewTouchActive(boolean active) {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            return;
        }
        try {
            bridge.notifyTouchActive(active);
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("notifyPreviewTouchActive", e);
        }
    }

    public static void setPreviewDisplayRefreshRateHz(float refreshHz) {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            return;
        }
        try {
            bridge.setDisplayRefreshRateHz(refreshHz);
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("setPreviewDisplayRefreshRateHz", e);
        }
    }

    /** 设置预览渲染最小帧间隔（ms）；画中画小窗限频至 20 FPS（50ms），默认 16ms */
    public static void setPreviewMinIntervalMs(int intervalMs) {
        PreviewDebugBridge bridge = previewDebugBridge;
        if (!isPreviewDebugBridgeAvailable(bridge)) {
            return;
        }
        try {
            bridge.setMinIntervalMs(intervalMs);
        } catch (UnsatisfiedLinkError e) {
            markPreviewDebugUnavailable("setPreviewMinIntervalMs", e);
        }
    }

    static void setPreviewDebugBridgeForTest(PreviewDebugBridge bridge) {
        previewDebugBridge = (bridge != null) ? bridge : DEFAULT_PREVIEW_DEBUG_BRIDGE;
        previewDebugNativeUnavailable = false;
        previewTelemetryDebugEnabled = false;
        previewPacingDebugEnabled = false;
        previewSmoothnessMode = PREVIEW_MODE_OFF;
    }

}
