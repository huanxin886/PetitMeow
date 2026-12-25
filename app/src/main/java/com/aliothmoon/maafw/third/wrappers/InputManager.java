package com.aliothmoon.maafw.third.wrappers;

import android.annotation.SuppressLint;
import android.view.Display;
import android.view.InputEvent;
import android.view.MotionEvent;

import androidx.annotation.RequiresApi;

import com.aliothmoon.maafw.constant.AndroidVersions;
import com.aliothmoon.maafw.third.FakeContext;
import com.aliothmoon.maafw.third.Ln;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

@SuppressLint("PrivateApi,DiscouragedPrivateApi")
public final class InputManager {

    public static final int INJECT_INPUT_EVENT_MODE_ASYNC = 0;
    public static final int INJECT_INPUT_EVENT_MODE_WAIT_FOR_RESULT = 1;
    public static final int INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH = 2;
    public static final String FAILURE_DISPATCHER_DROPPED = "DISPATCHER_DROPPED";
    public static final String FAILURE_SECURITY_INJECT_EVENTS = "SECURITY_EXCEPTION_INJECT_EVENTS";
    public static final String FAILURE_SET_DISPLAY_ID = "SET_DISPLAY_ID_FAILED";
    private static final String FAILURE_NULL_MANAGER = "NULL_MANAGER";

    /**
     * 最近一次直注入失败归因，避免 SecurityException("INJECT_EVENTS") 被静默折叠成普通 DROPPED。
     */
    public enum InjectionFailureKind {
        NONE,
        DISPATCHER_DROPPED,
        SECURITY_EXCEPTION,
        REFLECTION_ERROR
    }

    private final android.hardware.input.InputManager manager;
    private long lastPermissionLogDate;
    private final AtomicLong injectDropCount = new AtomicLong(0L);
    private final AtomicLong securityExceptionCount = new AtomicLong(0L);
    private final AtomicInteger consecutiveFailureCount = new AtomicInteger(0);
    private final AtomicReference<InjectionFailureKind> lastFailureKind =
            new AtomicReference<>(InjectionFailureKind.NONE);
    private final AtomicReference<String> lastFailureReason = new AtomicReference<>(null);

    private static volatile Method injectInputEventMethod;
    private static volatile Method setDisplayIdMethod;
    private static volatile boolean setDisplayIdUnsupported;
    private static Method getDisplayIdMethod;
    private static Method setActionButtonMethod;
    private static Method addUniqueIdAssociationByPortMethod;
    private static Method removeUniqueIdAssociationByPortMethod;
    private static Method setFocusedDisplayMethod;
    private static boolean setFocusedDisplayProbed;

    static InputManager create() {
        android.hardware.input.InputManager manager = (android.hardware.input.InputManager) FakeContext.get()
                .getSystemService(FakeContext.INPUT_SERVICE);
        return new InputManager(manager);
    }

    InputManager(android.hardware.input.InputManager manager) {
        this.manager = manager;
    }

    private static Method getInjectInputEventMethod() throws NoSuchMethodException {
        if (injectInputEventMethod == null) {
            injectInputEventMethod = android.hardware.input.InputManager.class.getMethod("injectInputEvent", InputEvent.class, int.class);
        }
        return injectInputEventMethod;
    }

    public boolean injectInputEvent(InputEvent inputEvent, int mode) {
        return injectInputEvent(inputEvent, mode, true);
    }

    /**
     * Android 14+ InputVerifier 内部自愈 CANCEL 探针专用发送入口：
     * 不递增全局丢弃/异常统计，也不改写最近失败归因，避免污染业务触控诊断与回退门限。
     */
    public boolean injectInputEventWithoutTelemetry(InputEvent inputEvent, int mode) {
        return injectInputEvent(inputEvent, mode, false);
    }

    public boolean injectInputEvent(InputEvent inputEvent, int mode, boolean recordTelemetry) {
        if (manager == null) {
            if (recordTelemetry) {
                recordFailure(InjectionFailureKind.REFLECTION_ERROR, FAILURE_NULL_MANAGER);
                Ln.e("InputManager service is null");
            }
            return false;
        }
        try {
            return invokeInject(manager, getInjectInputEventMethod(), inputEvent, mode, recordTelemetry);
        } catch (NoSuchMethodException e) {
            if (recordTelemetry) {
                recordFailure(InjectionFailureKind.REFLECTION_ERROR, "NO_SUCH_METHOD:injectInputEvent");
                Ln.e("Could not resolve InputManager.injectInputEvent", e);
            }
            return false;
        }
    }

    /**
     * 执行反射注入并维护结构化失败计数与归因，严禁静默吞掉 INJECT_EVENTS SecurityException。
     */
    boolean invokeInject(Object target, Method method, InputEvent inputEvent, int mode) {
        return invokeInject(target, method, inputEvent, mode, true);
    }

    boolean invokeInject(Object target, Method method, InputEvent inputEvent, int mode, boolean recordTelemetry) {
        try {
            Object raw = method.invoke(target, inputEvent, mode);
            if (Boolean.TRUE.equals(raw)) {
                if (recordTelemetry) {
                    consecutiveFailureCount.set(0);
                    lastFailureKind.set(InjectionFailureKind.NONE);
                    lastFailureReason.set(null);
                }
                return true;
            }
            if (recordTelemetry) {
                injectDropCount.incrementAndGet();
                recordFailure(InjectionFailureKind.DISPATCHER_DROPPED, "DISPATCHER_DROPPED");
            }
            return false;
        } catch (ReflectiveOperationException e) {
            if (!recordTelemetry) {
                return false;
            }
            if (e instanceof InvocationTargetException) {
                Throwable cause = e.getCause();
                if (cause instanceof SecurityException) {
                    long secCount = securityExceptionCount.incrementAndGet();
                    String message = cause.getMessage();
                    boolean isInjectPermission = message != null && message.contains("INJECT_EVENTS");
                    String reason = isInjectPermission
                            ? "SECURITY_EXCEPTION_INJECT_EVENTS"
                            : formatFailureReason("SECURITY_EXCEPTION", cause);
                    int consecutive = recordFailure(InjectionFailureKind.SECURITY_EXCEPTION, reason);
                    // 首次出现必须立即记录完整归因，后续按 3 秒节流防刷屏
                    long now = System.currentTimeMillis();
                    if (consecutive == 1 || lastPermissionLogDate <= now - 3000) {
                        Ln.e("InputManager.injectInputEvent rejected: reason=" + reason
                                + " securityCount=" + secCount
                                + " consecutive=" + consecutive
                                + " detail=" + (message == null ? "<none>" : message));
                        if (isInjectPermission) {
                            Ln.e("Make sure \"USB debugging (Security Settings)\" is enabled or enable Root preserve-uid mode.");
                        }
                        lastPermissionLogDate = now;
                    }
                    return false;
                }
                if (cause != null) {
                    String reason = formatFailureReason("INVOCATION_TARGET", cause);
                    recordFailure(InjectionFailureKind.REFLECTION_ERROR, reason);
                    Ln.e("Could not invoke injectInputEvent: " + reason, cause);
                    return false;
                }
            }
            String reason = formatFailureReason("REFLECTION_ERROR", e);
            recordFailure(InjectionFailureKind.REFLECTION_ERROR, reason);
            Ln.e("Could not invoke injectInputEvent: " + reason, e);
            return false;
        }
    }

    private int recordFailure(InjectionFailureKind kind, String reason) {
        lastFailureKind.set(kind);
        lastFailureReason.set(reason);
        return consecutiveFailureCount.incrementAndGet();
    }

    private static String formatFailureReason(String prefix, Throwable error) {
        String simple = error.getClass().getSimpleName();
        String msg = error.getMessage();
        if (msg == null || msg.trim().isEmpty()) {
            return prefix + ":" + simple;
        }
        String clean = msg.replace('\r', ' ').replace('\n', ' ').trim();
        if (clean.length() > 120) {
            clean = clean.substring(0, 120);
        }
        return prefix + ":" + simple + ":" + clean;
    }

    public InjectionFailureKind getLastFailureKind() {
        return lastFailureKind.get();
    }

    public String getLastFailureReason() {
        return lastFailureReason.get();
    }

    public long getInjectDropCount() {
        return injectDropCount.get();
    }

    public long getSecurityExceptionCount() {
        return securityExceptionCount.get();
    }

    public int getConsecutiveFailureCount() {
        return consecutiveFailureCount.get();
    }

    public void resetDiagnosticsForTest() {
        lastPermissionLogDate = 0L;
        injectDropCount.set(0L);
        securityExceptionCount.set(0L);
        consecutiveFailureCount.set(0);
        lastFailureKind.set(InjectionFailureKind.NONE);
        lastFailureReason.set(null);
    }

    public static String getDisplayIdForLog(InputEvent inputEvent) {
        try {
            if (getDisplayIdMethod == null) {
                getDisplayIdMethod = InputEvent.class.getMethod("getDisplayId");
            }
            return String.valueOf(getDisplayIdMethod.invoke(inputEvent));
        } catch (ReflectiveOperationException e) {
            return "unavailable:" + e.getClass().getSimpleName();
        }
    }

    private static Method getSetDisplayIdMethod() throws NoSuchMethodException {
        if (setDisplayIdMethod == null) {
            setDisplayIdMethod = InputEvent.class.getMethod("setDisplayId", int.class);
        }
        return setDisplayIdMethod;
    }

    public static boolean setDisplayId(InputEvent inputEvent, int displayId) {
        if (setDisplayIdUnsupported) {
            return displayId == Display.DEFAULT_DISPLAY;
        }
        try {
            Method method = getSetDisplayIdMethod();
            method.invoke(inputEvent, displayId);
            return true;
        } catch (NoSuchMethodException e) {
            setDisplayIdUnsupported = true;
            if (displayId == Display.DEFAULT_DISPLAY) {
                return true;
            }
            Ln.e("Cannot associate a display id to the input event", e);
            return false;
        } catch (ReflectiveOperationException e) {
            Ln.e("Cannot associate a display id to the input event", e);
            // 主屏退回不设屏直接注入
            return displayId == Display.DEFAULT_DISPLAY;
        }
    }

    private static Method getSetActionButtonMethod() throws NoSuchMethodException {
        if (setActionButtonMethod == null) {
            setActionButtonMethod = MotionEvent.class.getMethod("setActionButton", int.class);
        }
        return setActionButtonMethod;
    }

    public static boolean setActionButton(MotionEvent motionEvent, int actionButton) {
        try {
            Method method = getSetActionButtonMethod();
            method.invoke(motionEvent, actionButton);
            return true;
        } catch (ReflectiveOperationException e) {
            Ln.e("Cannot set action button on MotionEvent", e);
            return false;
        }
    }

    private static Method getAddUniqueIdAssociationByPortMethod() throws NoSuchMethodException {
        if (addUniqueIdAssociationByPortMethod == null) {
            addUniqueIdAssociationByPortMethod = android.hardware.input.InputManager.class.getMethod(
                    "addUniqueIdAssociationByPort", String.class, String.class);
        }
        return addUniqueIdAssociationByPortMethod;
    }

    @RequiresApi(AndroidVersions.API_35_ANDROID_15)
    public void addUniqueIdAssociationByPort(String inputPort, String uniqueId) {
        try {
            Method method = getAddUniqueIdAssociationByPortMethod();
            method.invoke(manager, inputPort, uniqueId);
        } catch (ReflectiveOperationException e) {
            Ln.e("Cannot add unique id association by port", e);
        }
    }

    private static Method getRemoveUniqueIdAssociationByPortMethod() throws NoSuchMethodException {
        if (removeUniqueIdAssociationByPortMethod == null) {
            removeUniqueIdAssociationByPortMethod = android.hardware.input.InputManager.class.getMethod(
                    "removeUniqueIdAssociationByPort", String.class);
        }
        return removeUniqueIdAssociationByPortMethod;
    }

    @RequiresApi(AndroidVersions.API_35_ANDROID_15)
    public void removeUniqueIdAssociationByPort(String inputPort) {
        try {
            Method method = getRemoveUniqueIdAssociationByPortMethod();
            method.invoke(manager, inputPort);
        } catch (ReflectiveOperationException e) {
            Ln.e("Cannot remove unique id association by port", e);
        }
    }

    /**
     * 安全反射尝试设置输入焦点屏（部分 ROM 需配合 WindowManager 恢复主屏 Display #0 焦点），全异常回退 false。
     */
    public boolean setFocusedDisplay(int displayId) {
        if (displayId < 0 || manager == null) {
            return false;
        }
        try {
            if (!setFocusedDisplayProbed) {
                setFocusedDisplayProbed = true;
                try {
                    setFocusedDisplayMethod = android.hardware.input.InputManager.class
                            .getMethod("setFocusedDisplay", int.class);
                } catch (NoSuchMethodException ignored) {
                    setFocusedDisplayMethod = null;
                }
            }
            if (setFocusedDisplayMethod == null) {
                return false;
            }
            setFocusedDisplayMethod.invoke(manager, displayId);
            return true;
        } catch (Throwable t) {
            Ln.w("InputManager.setFocusedDisplay(" + displayId + ") downgraded: " + t.getClass().getSimpleName());
            return false;
        }
    }
}
