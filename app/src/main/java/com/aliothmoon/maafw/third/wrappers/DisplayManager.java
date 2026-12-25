package com.aliothmoon.maafw.third.wrappers;

import android.annotation.SuppressLint;
import android.content.Context;
import android.hardware.display.VirtualDisplay;
import android.os.Build;
import android.os.Handler;
import android.view.Display;
import android.view.Surface;

import com.aliothmoon.maafw.constant.AndroidVersions;
import com.aliothmoon.maafw.third.Command;
import com.aliothmoon.maafw.third.DisplayInfo;
import com.aliothmoon.maafw.third.FakeContext;
import com.aliothmoon.maafw.third.Ln;
import com.aliothmoon.maafw.third.Size;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

@SuppressLint("PrivateApi,DiscouragedPrivateApi")
public final class DisplayManager {

    // android.hardware.display.DisplayManager.EVENT_FLAG_DISPLAY_CHANGED
    public static final long EVENT_FLAG_DISPLAY_CHANGED = 1L << 2;

    public static final String VD_CREATE_PATH_CONFIG_BUILDER_60HZ = "config_builder_60hz";
    public static final String VD_CREATE_PATH_LEGACY_6ARG_FALLBACK = "legacy_6arg_fallback";
    public static final float VD_REQUESTED_REFRESH_RATE_HZ = 60f;
    public static final float VD_MIN_EXPERIMENTAL_REFRESH_RATE_HZ = 15f;
    public static final float VD_MAX_BOOST_REFRESH_RATE_HZ = 120f;
    private static final float HIGH_REFRESH_PANEL_MIN_HZ = 90f;
    // 可选实验刷新率覆盖（0f 表示关闭，严格维持默认 60f，仅用于后续 30Hz vs 60Hz 真机对比实验）
    private static volatile float experimentalRefreshRateOverrideHz = 0f;
    private static final String VIRTUAL_DISPLAY_CONFIG_CLASS = "android.hardware.display.VirtualDisplayConfig";
    private static final String VIRTUAL_DISPLAY_CONFIG_BUILDER_CLASS =
            "android.hardware.display.VirtualDisplayConfig$Builder";

    public static final class VirtualDisplayCreationResult {
        private final VirtualDisplay virtualDisplay;
        private final String creationPath;
        private final float requestedRefreshRate;
        private final String fallbackReason;

        public VirtualDisplayCreationResult(
                VirtualDisplay virtualDisplay,
                String creationPath,
                float requestedRefreshRate,
                String fallbackReason) {
            this.virtualDisplay = virtualDisplay;
            this.creationPath = creationPath;
            this.requestedRefreshRate = requestedRefreshRate;
            this.fallbackReason = fallbackReason;
        }

        public VirtualDisplay getVirtualDisplay() {
            return virtualDisplay;
        }

        public String getCreationPath() {
            return creationPath;
        }

        public float getRequestedRefreshRate() {
            return requestedRefreshRate;
        }

        public String getFallbackReason() {
            return fallbackReason;
        }
    }

    interface VirtualDisplayCreator {
        VirtualDisplay create() throws Throwable;
    }

    public interface DisplayListener {
        /**
         * Called whenever the properties of a logical {@link Display},
         * such as size and density, have changed.
         *
         * @param displayId The id of the logical display that changed.
         */
        void onDisplayChanged(int displayId);
    }

    public static final class DisplayListenerHandle {
        private final Object displayListenerProxy;
        private DisplayListenerHandle(Object displayListenerProxy) {
            this.displayListenerProxy = displayListenerProxy;
        }
    }

    private final Object manager; // instance of hidden class android.hardware.display.DisplayManagerGlobal
    private Method getDisplayInfoMethod;
    private Method createVirtualDisplayMethod;

    static DisplayManager create() {
        try {
            Class<?> clazz = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Method getInstanceMethod = clazz.getDeclaredMethod("getInstance");
            Object dmg = getInstanceMethod.invoke(null);
            return new DisplayManager(dmg);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    private DisplayManager(Object manager) {
        this.manager = manager;
    }

    // public to call it from unit tests
    public static DisplayInfo parseDisplayInfo(String dumpsysDisplayOutput, int displayId) {
        Pattern regex = Pattern.compile(
                "^    mOverrideDisplayInfo=DisplayInfo\\{\".*?, displayId " + displayId + ".*?(, FLAG_.*)?, real ([0-9]+) x ([0-9]+).*?, "
                        + "rotation ([0-9]+).*?, density ([0-9]+).*?, layerStack ([0-9]+)",
                Pattern.MULTILINE);
        Matcher m = regex.matcher(dumpsysDisplayOutput);
        if (!m.find()) {
            return null;
        }
        int flags = parseDisplayFlags(m.group(1));
        int width = Integer.parseInt(m.group(2));
        int height = Integer.parseInt(m.group(3));
        int rotation = Integer.parseInt(m.group(4));
        int density = Integer.parseInt(m.group(5));
        int layerStack = Integer.parseInt(m.group(6));

        return new DisplayInfo(displayId, new Size(width, height), rotation, layerStack, flags, density, null);
    }

    private static DisplayInfo getDisplayInfoFromDumpsysDisplay(int displayId) {
        try {
            String dumpsysDisplayOutput = Command.execReadOutput("dumpsys", "display");
            return parseDisplayInfo(dumpsysDisplayOutput, displayId);
        } catch (Exception e) {
            Ln.e("Could not get display info from \"dumpsys display\" output", e);
            return null;
        }
    }

    private static int parseDisplayFlags(String text) {
        if (text == null) {
            return 0;
        }

        int flags = 0;
        Pattern regex = Pattern.compile("FLAG_[A-Z_]+");
        Matcher m = regex.matcher(text);
        while (m.find()) {
            String flagString = m.group();
            try {
                Field filed = Display.class.getDeclaredField(flagString);
                flags |= filed.getInt(null);
            } catch (ReflectiveOperationException e) {
                // Silently ignore, some flags reported by "dumpsys display" are @TestApi
            }
        }
        return flags;
    }

    // getDisplayInfo() may be used from both the Controller thread and the video (main) thread
    private synchronized Method getGetDisplayInfoMethod() throws NoSuchMethodException {
        if (getDisplayInfoMethod == null) {
            getDisplayInfoMethod = manager.getClass().getMethod("getDisplayInfo", int.class);
        }
        return getDisplayInfoMethod;
    }

    // Android 12 起才有，取不到返回 -1
    public int getDisplayGroupId(int displayId) {
        try {
            Object displayInfo = getGetDisplayInfoMethod().invoke(manager, displayId);
            if (displayInfo == null) {
                return -1;
            }
            return displayInfo.getClass().getDeclaredField("displayGroupId").getInt(displayInfo);
        } catch (ReflectiveOperationException | LinkageError | RuntimeException e) {
            return -1;
        }
    }

    /** 只读查询虚拟屏当前渲染刷新率（Hz）；取不到返回 -1f，绝不抛异常阻断建屏 */
    public float getDisplayRenderFrameRate(int displayId) {
        try {
            Object displayInfo = getGetDisplayInfoMethod().invoke(manager, displayId);
            return extractRenderFrameRate(displayInfo);
        } catch (ReflectiveOperationException | LinkageError | RuntimeException e) {
            return -1f;
        }
    }

    static float extractRenderFrameRate(Object displayInfo) {
        if (displayInfo == null) {
            return -1f;
        }
        Class<?> cls = displayInfo.getClass();
        try {
            Field field = cls.getDeclaredField("renderFrameRate");
            field.setAccessible(true);
            float rate = field.getFloat(displayInfo);
            if (rate > 0f && Float.isFinite(rate)) {
                return rate;
            }
        } catch (ReflectiveOperationException | LinkageError | RuntimeException ignored) {
            // 低版本或魔改 DisplayInfo 无 renderFrameRate 字段时继续尝试 getRefreshRate()
        }
        try {
            Object rateObj = cls.getMethod("getRefreshRate").invoke(displayInfo);
            if (rateObj instanceof Number) {
                float rate = ((Number) rateObj).floatValue();
                if (rate > 0f && Float.isFinite(rate)) {
                    return rate;
                }
            }
        } catch (ReflectiveOperationException | LinkageError | RuntimeException ignored) {
            // 仅作只读诊断，不可用时回退 -1f
        }
        return -1f;
    }

    public DisplayInfo getDisplayInfo(int displayId) {
        try {
            Method method = getGetDisplayInfoMethod();
            Object displayInfo = method.invoke(manager, displayId);
            if (displayInfo == null) {
                // fallback when displayInfo is null
                return getDisplayInfoFromDumpsysDisplay(displayId);
            }
            Class<?> cls = displayInfo.getClass();
            // width and height already take the rotation into account
            int width = cls.getDeclaredField("logicalWidth").getInt(displayInfo);
            int height = cls.getDeclaredField("logicalHeight").getInt(displayInfo);
            int rotation = cls.getDeclaredField("rotation").getInt(displayInfo);
            int layerStack = cls.getDeclaredField("layerStack").getInt(displayInfo);
            int flags = cls.getDeclaredField("flags").getInt(displayInfo);
            int dpi = cls.getDeclaredField("logicalDensityDpi").getInt(displayInfo);
            String uniqueId = (String) cls.getDeclaredField("uniqueId").get(displayInfo);
            return new DisplayInfo(displayId, new Size(width, height), rotation, layerStack, flags, dpi, uniqueId);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    public int[] getDisplayIds() {
        try {
            return (int[]) manager.getClass().getMethod("getDisplayIds").invoke(manager);
        } catch (ReflectiveOperationException e) {
            throw new AssertionError(e);
        }
    }

    private Method getCreateVirtualDisplayMethod() throws NoSuchMethodException {
        if (createVirtualDisplayMethod == null) {
            createVirtualDisplayMethod = android.hardware.display.DisplayManager.class
                    .getMethod("createVirtualDisplay", String.class, int.class, int.class, int.class, Surface.class);
        }
        return createVirtualDisplayMethod;
    }

    public VirtualDisplay createVirtualDisplay(String name, int width, int height, int displayIdToMirror, Surface surface) throws Exception {
        Method method = getCreateVirtualDisplayMethod();
        return (VirtualDisplay) method.invoke(null, name, width, height, displayIdToMirror, surface);
    }

    public VirtualDisplay createNewVirtualDisplay(String name, int width, int height, int dpi, Surface surface, int flags) throws Exception {
        return createNewVirtualDisplayWithDiagnostics(name, width, height, dpi, surface, flags).getVirtualDisplay();
    }

    /**
     * 设置或清除可选虚拟屏实验刷新率钩子（仅用于真机 30Hz vs 60Hz 对比实验）；
     * 默认 0f（关闭），传入 <= 0、NaN 或越界值均清零并严格保持 60Hz 默认行为。
     */
    public static void setExperimentalRefreshRateHz(float refreshRateHz) {
        if (isValidExperimentalRefreshRate(refreshRateHz)) {
            experimentalRefreshRateOverrideHz = refreshRateHz;
        } else {
            experimentalRefreshRateOverrideHz = 0f;
        }
    }

    /** 返回当前实验刷新率覆盖值；0f 表示未启用实验覆盖（走默认 60Hz 逻辑）。 */
    public static float getExperimentalRefreshRateHz() {
        return experimentalRefreshRateOverrideHz;
    }

    private static boolean isValidExperimentalRefreshRate(float refreshRateHz) {
        return Float.isFinite(refreshRateHz)
                && refreshRateHz >= VD_MIN_EXPERIMENTAL_REFRESH_RATE_HZ
                && refreshRateHz <= VD_MAX_BOOST_REFRESH_RATE_HZ;
    }

    /**
     * 根据主屏刷新率与焦点增强开关推导 API 34+ VirtualDisplayConfig.Builder 请求刷新率：
     * - 未设置实验覆盖且关闭增强时严格固定请求 60Hz（默认行为不变）；
     * - 开启焦点增强且主屏为 >=90Hz 高刷 LTPO 屏时，按主屏能力请求上限 120Hz，避免 VRR 后台降分频锁 15 帧。
     */
    public static float resolveRequestedRefreshRate(float primaryRefreshRateHz, boolean focusBoostEnabled) {
        return resolveRequestedRefreshRate(
                primaryRefreshRateHz, focusBoostEnabled, experimentalRefreshRateOverrideHz);
    }

    /** 可显式传入实验覆盖刷新率（[15f, 120f]）的重载；0f 或非法值严格回退默认 60Hz 策略。 */
    public static float resolveRequestedRefreshRate(
            float primaryRefreshRateHz,
            boolean focusBoostEnabled,
            float experimentalOverrideHz) {
        if (isValidExperimentalRefreshRate(experimentalOverrideHz)) {
            return experimentalOverrideHz;
        }
        if (!focusBoostEnabled) {
            return VD_REQUESTED_REFRESH_RATE_HZ;
        }
        if (Float.isFinite(primaryRefreshRateHz) && primaryRefreshRateHz >= HIGH_REFRESH_PANEL_MIN_HZ) {
            return Math.min(primaryRefreshRateHz, VD_MAX_BOOST_REFRESH_RATE_HZ);
        }
        return VD_REQUESTED_REFRESH_RATE_HZ;
    }

    /**
     * API 34+ 优先通过 VirtualDisplayConfig.Builder 显式申报刷新率（默认 60Hz，高刷焦点增强下可安全请求更高刷新率），
     * 规避旧 6 参接口 `supportedRefreshRates=[]` 触发 OEM 省电降半频（30 -> 15 FPS）；任意反射/链接/安全/运行期异常
     * 安全回退 60Hz 或旧 6 参接口（若旧接口同样抛 SecurityException 则继续向上传播以触发 flagTier 降级）。
     */
    public VirtualDisplayCreationResult createNewVirtualDisplayWithDiagnostics(
            String name,
            int width,
            int height,
            int dpi,
            Surface surface,
            int flags) throws Exception {
        return createNewVirtualDisplayWithDiagnostics(
                name, width, height, dpi, surface, flags, VD_REQUESTED_REFRESH_RATE_HZ);
    }

    public VirtualDisplayCreationResult createNewVirtualDisplayWithDiagnostics(
            String name,
            int width,
            int height,
            int dpi,
            Surface surface,
            int flags,
            float requestedRefreshRate) throws Exception {
        Constructor<android.hardware.display.DisplayManager> ctor =
                android.hardware.display.DisplayManager.class.getDeclaredConstructor(Context.class);
        ctor.setAccessible(true);
        android.hardware.display.DisplayManager dm = ctor.newInstance(FakeContext.get());
        float safeRate = (Float.isFinite(requestedRefreshRate) && requestedRefreshRate > 0f)
                ? requestedRefreshRate
                : VD_REQUESTED_REFRESH_RATE_HZ;
        return createVirtualDisplayWithRefreshRateFallback(
                Build.VERSION.SDK_INT,
                safeRate,
                () -> createVirtualDisplayViaConfigReflection(
                        dm,
                        VIRTUAL_DISPLAY_CONFIG_CLASS,
                        VIRTUAL_DISPLAY_CONFIG_BUILDER_CLASS,
                        name,
                        width,
                        height,
                        dpi,
                        surface,
                        flags,
                        safeRate),
                Math.round(safeRate) != Math.round(VD_REQUESTED_REFRESH_RATE_HZ)
                        ? () -> createVirtualDisplayViaConfigReflection(
                                dm,
                                VIRTUAL_DISPLAY_CONFIG_CLASS,
                                VIRTUAL_DISPLAY_CONFIG_BUILDER_CLASS,
                                name,
                                width,
                                height,
                                dpi,
                                surface,
                                flags,
                                VD_REQUESTED_REFRESH_RATE_HZ)
                        : null,
                () -> dm.createVirtualDisplay(name, width, height, dpi, surface, flags));
    }

    static VirtualDisplay createVirtualDisplayViaConfigReflection(
            Object displayManagerInstance,
            String configClassName,
            String builderClassName,
            String name,
            int width,
            int height,
            int dpi,
            Surface surface,
            int flags,
            float requestedRefreshRate) throws Throwable {
        Class<?> configClass = Class.forName(configClassName);
        Class<?> builderClass = Class.forName(builderClassName);
        Constructor<?> builderCtor = builderClass.getConstructor(String.class, int.class, int.class, int.class);
        Object builder = builderCtor.newInstance(name, width, height, dpi);
        if (surface != null) {
            builderClass.getMethod("setSurface", Surface.class).invoke(builder, surface);
        }
        builderClass.getMethod("setFlags", int.class).invoke(builder, flags);
        builderClass.getMethod("setRequestedRefreshRate", float.class).invoke(builder, requestedRefreshRate);
        Object config = builderClass.getMethod("build").invoke(builder);
        Method createMethod = displayManagerInstance.getClass().getMethod("createVirtualDisplay", configClass);
        Object result = createMethod.invoke(displayManagerInstance, config);
        if (result == null) {
            throw new IllegalStateException("createVirtualDisplay(VirtualDisplayConfig) returned null");
        }
        return (VirtualDisplay) result;
    }

    static VirtualDisplayCreationResult createVirtualDisplayWithRefreshRateFallback(
            int sdkInt,
            float requestedRefreshRate,
            VirtualDisplayCreator configCreator,
            VirtualDisplayCreator legacyCreator) throws Exception {
        return createVirtualDisplayWithRefreshRateFallback(
                sdkInt, requestedRefreshRate, configCreator, null, legacyCreator);
    }

    static VirtualDisplayCreationResult createVirtualDisplayWithRefreshRateFallback(
            int sdkInt,
            float requestedRefreshRate,
            VirtualDisplayCreator configCreator,
            VirtualDisplayCreator fallback60HzCreator,
            VirtualDisplayCreator legacyCreator) throws Exception {
        String fallbackReason;
        if (sdkInt >= AndroidVersions.API_34_ANDROID_14 && requestedRefreshRate > 0f) {
            try {
                VirtualDisplay vd = configCreator.create();
                if (vd != null) {
                    return new VirtualDisplayCreationResult(
                            vd,
                            creationPathForRefreshRate(requestedRefreshRate),
                            requestedRefreshRate,
                            null);
                }
                fallbackReason = "config_builder_returned_null";
                Ln.w("VirtualDisplayConfig.Builder(" + requestedRefreshRate
                        + "Hz) returned null, falling back");
            } catch (Throwable t) {
                Throwable root = unwrapInvocationTarget(t);
                if (isRecoverableConfigFailure(root)) {
                    fallbackReason = formatFailureReason(root);
                    Ln.w("VirtualDisplayConfig.Builder(" + requestedRefreshRate + "Hz) failed ("
                            + fallbackReason + "), falling back");
                } else if (root instanceof Error) {
                    throw (Error) root;
                } else if (root instanceof Exception) {
                    throw (Exception) root;
                } else {
                    throw new RuntimeException(root);
                }
            }

            // 非 60Hz（如 120Hz 高刷或 30Hz 实验档）建屏失败时先回退重试 60Hz，如实记录生效路径与原因
            if (Math.round(requestedRefreshRate) != Math.round(VD_REQUESTED_REFRESH_RATE_HZ)
                    && fallback60HzCreator != null) {
                String highRateFailure = fallbackReason;
                try {
                    VirtualDisplay vd60 = fallback60HzCreator.create();
                    if (vd60 != null) {
                        return new VirtualDisplayCreationResult(
                                vd60,
                                VD_CREATE_PATH_CONFIG_BUILDER_60HZ,
                                VD_REQUESTED_REFRESH_RATE_HZ,
                                "downgraded_from_" + Math.round(requestedRefreshRate) + "hz:" + highRateFailure);
                    }
                    fallbackReason = "config_builder_60hz_returned_null";
                    Ln.w("VirtualDisplayConfig.Builder(60Hz) fallback returned null, falling back to legacy 6-arg");
                } catch (Throwable t60) {
                    Throwable root60 = unwrapInvocationTarget(t60);
                    if (isRecoverableConfigFailure(root60)) {
                        fallbackReason = formatFailureReason(root60);
                        Ln.w("VirtualDisplayConfig.Builder(60Hz) fallback failed (" + fallbackReason
                                + "), falling back to legacy 6-arg createVirtualDisplay");
                    } else if (root60 instanceof Error) {
                        throw (Error) root60;
                    } else if (root60 instanceof Exception) {
                        throw (Exception) root60;
                    } else {
                        throw new RuntimeException(root60);
                    }
                }
            }
        } else {
            fallbackReason = sdkInt < AndroidVersions.API_34_ANDROID_14
                    ? "api_below_34"
                    : "refresh_rate_disabled";
        }

        try {
            VirtualDisplay vd = legacyCreator.create();
            return new VirtualDisplayCreationResult(
                    vd,
                    VD_CREATE_PATH_LEGACY_6ARG_FALLBACK,
                    0f,
                    fallbackReason);
        } catch (Throwable t) {
            Throwable root = unwrapInvocationTarget(t);
            if (root instanceof Exception) {
                throw (Exception) root;
            }
            if (root instanceof Error) {
                throw (Error) root;
            }
            throw new RuntimeException(root);
        }
    }

    private static String creationPathForRefreshRate(float requestedRefreshRate) {
        return Math.round(requestedRefreshRate) == Math.round(VD_REQUESTED_REFRESH_RATE_HZ)
                ? VD_CREATE_PATH_CONFIG_BUILDER_60HZ
                : ("config_builder_" + Math.round(requestedRefreshRate) + "hz");
    }

    private static boolean isRecoverableConfigFailure(Throwable root) {
        return root instanceof LinkageError
                || root instanceof ReflectiveOperationException
                || root instanceof SecurityException
                || root instanceof RuntimeException;
    }

    private static Throwable unwrapInvocationTarget(Throwable t) {
        Throwable current = t;
        while (current instanceof InvocationTargetException && current.getCause() != null) {
            current = current.getCause();
        }
        return current;
    }

    private static String formatFailureReason(Throwable t) {
        String msg = t.getMessage();
        return (msg == null || msg.isEmpty())
                ? t.getClass().getSimpleName()
                : t.getClass().getSimpleName() + ": " + msg;
    }

    public DisplayListenerHandle registerDisplayListener(DisplayListener listener, Handler handler) {
        try {
            Class<?> displayListenerClass = Class.forName("android.hardware.display.DisplayManager$DisplayListener");
            Object displayListenerProxy = Proxy.newProxyInstance(
                    ClassLoader.getSystemClassLoader(),
                    new Class[] {displayListenerClass},
                    (proxy, method, args) -> {
                        if ("onDisplayChanged".equals(method.getName())) {
                            listener.onDisplayChanged((int) args[0]);
                        }
                        if ("toString".equals(method.getName())) {
                            return "DisplayListener";
                        }
                        return null;
                    });
            try {
                manager.getClass()
                        .getMethod("registerDisplayListener", displayListenerClass, Handler.class, long.class, String.class)
                        .invoke(manager, displayListenerProxy, handler, EVENT_FLAG_DISPLAY_CHANGED, FakeContext.PACKAGE_NAME);
            } catch (NoSuchMethodException e) {
                try {
                    manager.getClass()
                            .getMethod("registerDisplayListener", displayListenerClass, Handler.class, long.class)
                            .invoke(manager, displayListenerProxy, handler, EVENT_FLAG_DISPLAY_CHANGED);
                } catch (NoSuchMethodException e2) {
                    manager.getClass()
                            .getMethod("registerDisplayListener", displayListenerClass, Handler.class)
                            .invoke(manager, displayListenerProxy, handler);
                }
            }

            return new DisplayListenerHandle(displayListenerProxy);
        } catch (Exception e) {
            // Rotation and screen size won't be updated, not a fatal error
            Ln.e("Could not register display listener", e);
        }

        return null;
    }

    public void unregisterDisplayListener(DisplayListenerHandle listener) {
        try {
            Class<?> displayListenerClass = Class.forName("android.hardware.display.DisplayManager$DisplayListener");
            manager.getClass().getMethod("unregisterDisplayListener", displayListenerClass).invoke(manager, listener.displayListenerProxy);
        } catch (Exception e) {
            Ln.e("Could not unregister display listener", e);
        }
    }
}
