package com.aliothmoon.maafw.bridge;

import android.os.Build;
import android.os.RemoteException;
import android.os.SystemClock;
import android.view.Display;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.KeyEvent;
import android.view.MotionEvent;

import com.aliothmoon.maafw.ITouchEventCallback;
import com.aliothmoon.maafw.constant.AndroidVersions;
import com.aliothmoon.maafw.third.DisplayInfo;
import com.aliothmoon.maafw.third.Ln;
import com.aliothmoon.maafw.third.wrappers.InputManager;
import com.aliothmoon.maafw.third.wrappers.ServiceManager;

import java.util.Collections;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;


/**
 * 多指触控与按键注入：{@link TouchPointerSequence} 规划事件，{@link TouchInjectionSession} 按屏维护槽位与 Android 14+ InputVerifier 自愈
 */
public final class InputControlUtils {

    private static final String TAG = "InputControlUtils";
    private static final int DEFAULT_DEVICE_ID = 0;
    private static final int DEFAULT_SOURCE = InputDevice.SOURCE_TOUCHSCREEN;
    private static final long KEY_LOG_COOLDOWN_MS = 3_000L;
    private static final long DUMPSYS_RECOVERY_TIMEOUT_MS = 800L;
    private static final MotionEvent.PointerProperties[] POINTER_PROPERTIES =
            new MotionEvent.PointerProperties[TouchPointerSequence.MAX_CONTACTS];
    private static final MotionEvent.PointerCoords[] POINTER_COORDS =
            new MotionEvent.PointerCoords[TouchPointerSequence.MAX_CONTACTS];
    private static final String STAGE_SET_DISPLAY_ID = "SET_DISPLAY_ID";
    private static final String STAGE_INJECT = "INJECT_INPUT_EVENT";
    private static final ThreadLocal<String> LAST_INJECT_FAILURE_REASON = new ThreadLocal<>();
    private static final ThreadLocal<Boolean> LAST_INJECT_DISPATCHER_DROPPED = new ThreadLocal<>();
    private static final Map<String, Long> KEY_FAILURE_LOG_TIMES = new HashMap<>();

    /**
     * DELIVERED: MotionEvent injected and accepted by InputManager;
     * DROPPED: target display is alive, but InputManager rejected the event;
     * FAILED: injection path failed (display gone, setDisplayId failed, invalid contact);
     * NOOP: no MotionEvent emitted because the contact has no active slot.
     */
    public enum TouchResult { DELIVERED, DROPPED, FAILED, NOOP }

    public static final String BACKEND_INJECT = "inject";
    public static final String BACKEND_SHELL_FALLBACK = "shell_fallback";

    /**
     * 触控注入实时诊断快照：暴露给日志与 display.json 遥测，明确区分直注入丢弃、INJECT_EVENTS 权限拒绝与 shell 兜底成败。
     */
    public static final class TouchDiagnostics {
        public final String backend;
        public final long injectDropCount;
        public final long securityExceptionCount;
        public final int consecutiveFailureCount;
        public final String lastRejectionReason;
        public final long shellFallbackAttemptCount;
        public final long shellFallbackSuccessCount;
        public final long shellFallbackFailureCount;
        public final long runShellFallbackAttemptCount;
        public final long runShellFallbackSuccessCount;
        public final String lastShellFallbackOutcome;
        public final String lastShellFallbackError;
        public final boolean stickyShellFallbackActive;

        public TouchDiagnostics(
                String backend,
                long injectDropCount,
                long securityExceptionCount,
                int consecutiveFailureCount,
                String lastRejectionReason,
                long shellFallbackAttemptCount,
                long shellFallbackSuccessCount,
                long shellFallbackFailureCount,
                String lastShellFallbackOutcome,
                String lastShellFallbackError,
                boolean stickyShellFallbackActive) {
            this(
                    backend,
                    injectDropCount,
                    securityExceptionCount,
                    consecutiveFailureCount,
                    lastRejectionReason,
                    shellFallbackAttemptCount,
                    shellFallbackSuccessCount,
                    shellFallbackFailureCount,
                    shellFallbackAttemptCount,
                    shellFallbackSuccessCount,
                    lastShellFallbackOutcome,
                    lastShellFallbackError,
                    stickyShellFallbackActive);
        }

        public TouchDiagnostics(
                String backend,
                long injectDropCount,
                long securityExceptionCount,
                int consecutiveFailureCount,
                String lastRejectionReason,
                long shellFallbackAttemptCount,
                long shellFallbackSuccessCount,
                long shellFallbackFailureCount,
                long runShellFallbackAttemptCount,
                long runShellFallbackSuccessCount,
                String lastShellFallbackOutcome,
                String lastShellFallbackError,
                boolean stickyShellFallbackActive) {
            this.backend = backend;
            this.injectDropCount = injectDropCount;
            this.securityExceptionCount = securityExceptionCount;
            this.consecutiveFailureCount = consecutiveFailureCount;
            this.lastRejectionReason = lastRejectionReason;
            this.shellFallbackAttemptCount = shellFallbackAttemptCount;
            this.shellFallbackSuccessCount = shellFallbackSuccessCount;
            this.shellFallbackFailureCount = shellFallbackFailureCount;
            this.runShellFallbackAttemptCount = runShellFallbackAttemptCount;
            this.runShellFallbackSuccessCount = runShellFallbackSuccessCount;
            this.lastShellFallbackOutcome = lastShellFallbackOutcome;
            this.lastShellFallbackError = lastShellFallbackError;
            this.stickyShellFallbackActive = stickyShellFallbackActive;
        }
    }

    @FunctionalInterface
    interface EventFactory {
        MotionEvent obtain(long downTime, long eventTime, int action, int pointerCount,
                           MotionEvent.PointerProperties[] props, MotionEvent.PointerCoords[] coords);

        default MotionEvent obtain(long downTime, long eventTime, int action, int pointerCount,
                                   MotionEvent.PointerProperties[] props, MotionEvent.PointerCoords[] coords,
                                   int flags) {
            return obtain(downTime, eventTime, action, pointerCount, props, coords);
        }
    }

    static final EventFactory DEFAULT_EVENT_FACTORY = new EventFactory() {
        @Override
        public MotionEvent obtain(long downTime, long eventTime, int action, int pointerCount,
                                  MotionEvent.PointerProperties[] props, MotionEvent.PointerCoords[] coords) {
            return obtain(downTime, eventTime, action, pointerCount, props, coords, 0);
        }

        @Override
        public MotionEvent obtain(long downTime, long eventTime, int action, int pointerCount,
                                  MotionEvent.PointerProperties[] props, MotionEvent.PointerCoords[] coords,
                                  int flags) {
            return MotionEvent.obtain(
                    downTime, eventTime, action,
                    pointerCount, props, coords,
                    0, 0,
                    1.0f, 1.0f,
                    DEFAULT_DEVICE_ID, 0, DEFAULT_SOURCE, flags
            );
        }
    };

    interface StuckPointerQuery {
        List<Integer> query(int displayId);
    }

    static final StuckPointerQuery DEFAULT_STUCK_POINTER_QUERY = new StuckPointerQuery() {
        @Override
        public List<Integer> query(int displayId) {
            InputDispatcherSnapshot snapshot =
                    InputVerifierDump.captureSnapshot(displayId, DUMPSYS_RECOVERY_TIMEOUT_MS);
            if (snapshot == null) {
                return Collections.emptyList();
            }
            return snapshot.getStuckPointerIds();
        }
    };

    interface DisplayBridge {
        boolean setDisplayId(InputEvent event, int displayId);
        boolean isDisplayPresent(int displayId);
        String displaySnapshot(int displayId);
        String eventDisplayIdForLog(InputEvent event);
    }

    static final DisplayBridge DEFAULT_DISPLAY_BRIDGE = new DisplayBridge() {
        @Override
        public boolean setDisplayId(InputEvent event, int displayId) {
            return InputControlUtils.setDisplayIdDefault(event, displayId);
        }

        @Override
        public boolean isDisplayPresent(int displayId) {
            return InputControlUtils.isDisplayPresentDefault(displayId);
        }

        @Override
        public String displaySnapshot(int displayId) {
            return InputControlUtils.displaySnapshotDefault(displayId);
        }

        @Override
        public String eventDisplayIdForLog(InputEvent event) {
            return InputManager.getDisplayIdForLog(event);
        }
    };

    interface SdkIntProvider {
        int get();
    }

    static final SdkIntProvider DEFAULT_SDK_INT_PROVIDER = new SdkIntProvider() {
        @Override
        public int get() {
            return Build.VERSION.SDK_INT;
        }
    };

    static InputManager manager;
    static DisplayBridge displayBridge = DEFAULT_DISPLAY_BRIDGE;
    static EventFactory eventFactory = DEFAULT_EVENT_FACTORY;
    static StuckPointerQuery stuckPointerQuery = DEFAULT_STUCK_POINTER_QUERY;
    static SdkIntProvider sdkIntProvider = DEFAULT_SDK_INT_PROVIDER;
    private static volatile ITouchEventCallback touchCallback;
    private static long lastEventTimeMs = 0L;
    private static final TouchStreamEndTracker streamEndTracker = new TouchStreamEndTracker();
    /**
     * 解锁注入期间 >0：失败日志不带键码与坐标、不回调触控预览，PIN 与手势轨迹不能进可导出的日志；
     * 进程级而非线程级，任务线程此刻的失败日志也会打出 slots
     */
    private static final AtomicInteger SENSITIVE_DEPTH = new AtomicInteger();
    private static final String REDACTED = "<redacted>";
    private static final AtomicLong directDropCount = new AtomicLong(0L);
    private static final AtomicLong directSecurityExceptionCount = new AtomicLong(0L);
    private static final AtomicLong cancelFirstCount = new AtomicLong(0L);
    private static final AtomicInteger consecutiveDirectFailures = new AtomicInteger(0);
    private static final AtomicBoolean lastDirectFailureWasSecurityException = new AtomicBoolean(false);
    private static final AtomicReference<String> lastRejectionReason = new AtomicReference<>(null);
    private static final AtomicReference<String> activeTouchBackend = new AtomicReference<>(BACKEND_INJECT);

    static {
        for (int i = 0; i < TouchPointerSequence.MAX_CONTACTS; i++) {
            MotionEvent.PointerProperties props = new MotionEvent.PointerProperties();
            props.toolType = MotionEvent.TOOL_TYPE_FINGER;
            POINTER_PROPERTIES[i] = props;
            POINTER_COORDS[i] = new MotionEvent.PointerCoords();
        }
    }

    private static final TouchInjectionSession TOUCH_SESSION = new TouchInjectionSession(
            new TouchTransport() {
                @Override
                public InjectResult injectMotion(
                        int displayId,
                        long downTimeMs,
                        long eventTimeMs,
                        int actionMasked,
                        int changingIndex,
                        List<TouchPointerSequence.Pointer> pointers,
                        int flags,
                        boolean waitForFinish,
                        boolean isInternalRecovery
                ) {
                    boolean isUp = actionMasked == TouchPointerSequence.ACTION_UP
                            || actionMasked == TouchPointerSequence.ACTION_POINTER_UP;
                    int action = encodeAction(actionMasked, changingIndex);
                    int liftingIndex = isUp ? changingIndex : -1;
                    int mode = waitForFinish
                            ? InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH
                            : InputManager.INJECT_INPUT_EVENT_MODE_ASYNC;
                    MotionEvent event = obtainEvent(
                            pointers, downTimeMs, eventTimeMs, action, liftingIndex, flags);
                    long startMs = SystemClock.uptimeMillis();
                    TouchResult result = injectInternal(
                            event, pointers, displayId, mode, changingIndex, isInternalRecovery);
                    long elapsedMs = Math.max(0L, SystemClock.uptimeMillis() - startMs);
                    String failure = result == TouchResult.DELIVERED ? null : LAST_INJECT_FAILURE_REASON.get();
                    boolean dispatcherDropped = result != TouchResult.DELIVERED
                            && Boolean.TRUE.equals(LAST_INJECT_DISPATCHER_DROPPED.get());
                    return new InjectResult(result, failure, dispatcherDropped, elapsedMs);
                }

                @Override
                public void onPlanFailed(
                        TouchPointerSequence.Step step,
                        TouchPointerSequence.Kind kind,
                        int x,
                        int y,
                        int contact,
                        int displayId,
                        List<TouchPointerSequence.Pointer> currentSlots
                ) {
                    logPlanFailure(step, kind, x, y, contact, displayId, currentSlots);
                }

                @Override
                public void onCancelFirst(
                        int displayId,
                        List<TouchPointerSequence.Pointer> currentSlots
                ) {
                    long cfCount = cancelFirstCount.incrementAndGet();
                    Ln.w(TAG + ": touch cancelFirst triggered count=" + cfCount
                            + " displayId=" + displayId
                            + " slots=" + formatPointers(currentSlots));
                }

                @Override
                public void onStreamEnded(int displayId) {
                    recordStreamEnded(displayId);
                }

                @Override
                public List<Integer> queryStuckPointers(int displayId) {
                    List<Integer> ids = stuckPointerQuery.query(displayId);
                    return ids != null ? ids : Collections.emptyList();
                }

                @Override
                public long uptimeMillis() {
                    return SystemClock.uptimeMillis();
                }

                @Override
                public long nextEventTimeMs() {
                    return nextMonotonicEventTime();
                }

                @Override
                public void logWarn(String message) {
                    Ln.w(TAG + ": " + message);
                }

                @Override
                public void logInfo(String message) {
                    Ln.i(TAG + ": " + message);
                }
            },
            () -> sdkIntProvider.get() >= AndroidVersions.API_34_ANDROID_14
    );

    private InputControlUtils() {
    }

    private static InputManager getManager() {
        if (manager == null) {
            manager = ServiceManager.getInputManager();
        }
        return manager;
    }

    public static void resetDisplayDiagnostics(int displayId) {
        TOUCH_SESSION.resetDiagnostics(displayId);
    }

    public static TouchSessionDiagnostics consumeDisplayDiagnostics(int displayId) {
        return TOUCH_SESSION.consumeDiagnostics(displayId);
    }

    /**
     * liftingIndex 为正在抬起的手指（压力置 0），无则传 -1；CANCEL 全部置 0
     */
    private static MotionEvent obtainEvent(List<TouchPointerSequence.Pointer> pointers,
                                           long downTimeMs,
                                           long eventTimeMs,
                                           int action,
                                           int liftingIndex,
                                           int flags) {
        boolean cancel = (action & MotionEvent.ACTION_MASK) == MotionEvent.ACTION_CANCEL;
        int n = pointers.size();
        for (int i = 0; i < n; i++) {
            TouchPointerSequence.Pointer p = pointers.get(i);
            // contact 隔离手动与自动操作；发给应用的 pointerId 独立分配并保持稳定。
            POINTER_PROPERTIES[i].id = p.getPointerId();
            MotionEvent.PointerCoords coord = POINTER_COORDS[i];
            coord.x = Math.max(0, p.getX());
            coord.y = Math.max(0, p.getY());
            coord.pressure = (cancel || i == liftingIndex) ? 0.0f : 1.0f;
            coord.size = 1.0f;
        }
        // 单指走与 shell `input` 完全同构的构造。
        // 注意：不能在这写 `if (n == 1)` 调 14 参单指针重载——本工程 javac 开了 -Werror，
        // 那个重载在部分 SDK 上会因参数类型推断报 lossy conversion 而中断构建。
        return eventFactory.obtain(
                downTimeMs, eventTimeMs, action,
                n, POINTER_PROPERTIES, POINTER_COORDS,
                flags
        );
    }

    /**
     * reportIndex 为本次事件发生变化的手指，触控预览只上报这一根；pointers 是 event 的来源，只用于失败日志
     */
    static TouchResult inject(MotionEvent event, List<TouchPointerSequence.Pointer> pointers,
                              int displayId, int mode, int reportIndex) {
        return injectInternal(event, pointers, displayId, mode, reportIndex, false);
    }

    /**
     * [isInternalRecovery] 为 true 时表示 Android 14+ InputVerifier 内部自愈探针/清洗 CANCEL：
     * 不计入连续失败/丢弃遥测、不改写 lastRejectionReason、不触发预览回调或误清粘性兜底标记。
     */
    private static TouchResult injectInternal(MotionEvent event, List<TouchPointerSequence.Pointer> pointers,
                                              int displayId, int mode, int reportIndex,
                                              boolean isInternalRecovery) {
        LAST_INJECT_FAILURE_REASON.remove();
        LAST_INJECT_DISPATCHER_DROPPED.remove();
        try {
            if (!setDisplayId(event, displayId)) {
                LAST_INJECT_FAILURE_REASON.set(InputManager.FAILURE_SET_DISPLAY_ID);
                LAST_INJECT_DISPATCHER_DROPPED.set(Boolean.FALSE);
                if (!isInternalRecovery) {
                    int consecutive = consecutiveDirectFailures.incrementAndGet();
                    lastDirectFailureWasSecurityException.set(false);
                    lastRejectionReason.set(InputManager.FAILURE_SET_DISPLAY_ID);
                    recordTouchFailureToRing(
                            "inject_set_display_failed",
                            displayId,
                            actionName(event.getActionMasked()),
                            pointers,
                            reportIndex,
                            InputManager.InjectionFailureKind.REFLECTION_ERROR,
                            InputManager.FAILURE_SET_DISPLAY_ID,
                            consecutive
                    );
                    if (!isSensitiveInput()) {
                        logTouchFailure(event, pointers, reportIndex, displayId, mode, STAGE_SET_DISPLAY_ID, -1,
                                TouchResult.FAILED, InputManager.InjectionFailureKind.REFLECTION_ERROR,
                                InputManager.FAILURE_SET_DISPLAY_ID, consecutive);
                    }
                }
                return TouchResult.FAILED;
            }
            long start = SystemClock.elapsedRealtimeNanos();
            InputManager mgr = getManager();
            boolean delivered = isInternalRecovery
                    ? mgr.injectInputEventWithoutTelemetry(event, mode)
                    : mgr.injectInputEvent(event, mode);
            if (delivered) {
                if (!isInternalRecovery) {
                    consecutiveDirectFailures.set(0);
                    lastDirectFailureWasSecurityException.set(false);
                    if (displayId > 0) {
                        ShellTouchFallback.clearStickyDisplayIfMatches(displayId);
                    }
                    activeTouchBackend.set(BACKEND_INJECT);
                    lastRejectionReason.set(null);
                    // 仅在系统确认送达（DELIVERED）后再回调预览层，避免 DROPPED/FAILED 时画出“已点击”假圆点。
                    notifyTouchCallback(event, reportIndex);
                }
                return TouchResult.DELIVERED;
            }
            long injectNanos = SystemClock.elapsedRealtimeNanos() - start;
            boolean displayPresent = isDisplayPresent(displayId);
            if (isInternalRecovery) {
                TouchResult probeResult = displayPresent ? TouchResult.DROPPED : TouchResult.FAILED;
                LAST_INJECT_FAILURE_REASON.set(
                        displayPresent ? InputManager.FAILURE_DISPATCHER_DROPPED : "DISPLAY_NOT_PRESENT");
                LAST_INJECT_DISPATCHER_DROPPED.set(displayPresent);
                return probeResult;
            }
            InputManager.InjectionFailureKind failureKind = mgr.getLastFailureKind();
            String managerReason = mgr.getLastFailureReason();
            boolean isSecurityException = failureKind == InputManager.InjectionFailureKind.SECURITY_EXCEPTION;
            boolean isDispatcherDrop = failureKind == InputManager.InjectionFailureKind.DISPATCHER_DROPPED;
            TouchResult result = displayPresent ? TouchResult.DROPPED : TouchResult.FAILED;
            String effectiveReason = (managerReason != null && !managerReason.isEmpty())
                    ? managerReason
                    : (isSecurityException
                            ? InputManager.FAILURE_SECURITY_INJECT_EVENTS
                            : (displayPresent ? InputManager.FAILURE_DISPATCHER_DROPPED : "DISPLAY_NOT_PRESENT"));
            LAST_INJECT_FAILURE_REASON.set(effectiveReason);
            LAST_INJECT_DISPATCHER_DROPPED.set(isDispatcherDrop && displayPresent);
            if (isSecurityException) {
                directSecurityExceptionCount.incrementAndGet();
            } else if (result == TouchResult.DROPPED) {
                directDropCount.incrementAndGet();
            }
            int consecutive = consecutiveDirectFailures.incrementAndGet();
            lastDirectFailureWasSecurityException.set(isSecurityException);
            lastRejectionReason.set(effectiveReason);
            String diagEvent = isSecurityException
                    ? "inject_security_exception"
                    : (result == TouchResult.DROPPED ? "inject_dropped" : "inject_failed");
            recordTouchFailureToRing(
                    diagEvent,
                    displayId,
                    actionName(event.getActionMasked()),
                    pointers,
                    reportIndex,
                    failureKind,
                    effectiveReason,
                    consecutive
            );
            // 敏感输入期由 TouchInjectionSession 节流汇总日志，避免逐笔失败暴露解锁步数
            if (!isSensitiveInput()) {
                logTouchFailure(event, pointers, reportIndex, displayId, mode, STAGE_INJECT, injectNanos, result,
                        failureKind, effectiveReason, consecutive);
            }
            return result;
        } finally {
            event.recycle();
        }
    }

    public static void setTouchCallback(ITouchEventCallback callback) {
        touchCallback = callback;
    }

    /** 必须与 {@link #endSensitiveInput()} 成对，放在 try/finally 里 */
    public static void beginSensitiveInput() {
        SENSITIVE_DEPTH.incrementAndGet();
    }

    public static void endSensitiveInput() {
        SENSITIVE_DEPTH.decrementAndGet();
    }

    private static boolean isSensitiveInput() {
        return SENSITIVE_DEPTH.get() > 0;
    }

    static boolean isSensitiveInputActive() {
        return isSensitiveInput();
    }

    private static void recordTouchFailureToRing(
            String eventName,
            int displayId,
            String action,
            List<TouchPointerSequence.Pointer> pointers,
            int reportIndex,
            InputManager.InjectionFailureKind failureKind,
            String reason,
            int consecutive) {
        boolean sensitive = isSensitiveInput();
        int contact = DisplayInputDiagRing.NO_CONTACT;
        int x = DisplayInputDiagRing.NO_COORD;
        int y = DisplayInputDiagRing.NO_COORD;
        if (!sensitive && pointers != null && reportIndex >= 0 && reportIndex < pointers.size()) {
            TouchPointerSequence.Pointer p = pointers.get(reportIndex);
            contact = p.getContact();
            x = Math.round(p.getX());
            y = Math.round(p.getY());
        }
        DisplayInputDiagRing.recordTouchEvent(
                TAG,
                eventName,
                displayId,
                action,
                contact,
                x,
                y,
                failureKind == null ? "UNKNOWN" : failureKind.name(),
                sensitive ? "redacted" : reason,
                activeTouchBackend.get(),
                consecutive
        );
    }

    /** 主屏是否还有手指按着；各屏槽位独立，主屏与虚拟屏互不影响 */
    public static boolean hasActiveContacts() {
        return hasActiveContacts(Display.DEFAULT_DISPLAY);
    }

    /** 指定屏是否还有手指按着；各屏槽位严格按 displayId 隔离 */
    public static boolean hasActiveContacts(int displayId) {
        return TOUCH_SESSION.hasActiveContacts(displayId);
    }

    /** 任意屏是否还有手指按着（仅在缺少具体 displayId 的边界兜底检查时使用） */
    public static boolean hasAnyActiveContacts() {
        return TOUCH_SESSION.hasAnyActiveContacts();
    }

    /** 整体 CANCEL 并清空该屏槽位；没按着时什么也不发 */
    public static void cancel(int displayId) {
        cancelWithResult(displayId);
    }

    /**
     * 整体 CANCEL 并清空该屏槽位并返回送达结果；无在场触点时视为已清理返回 true。
     * 仅供特权内部清理与自动化收尾使用，不改变对外 cancelTouches 的虚拟屏安全边界。
     */
    public static boolean cancelWithResult(int displayId) {
        return TOUCH_SESSION.cancelWithResult(displayId);
    }

    /**
     * 清洗 Android 14+ InputVerifier 上指定虚拟屏（displayId > 0）的卡死注入触点；
     * 严格拒绝 Display #0 及非法屏号，供 VirtualDisplayInputRecovery L1 原地自愈调用。
     */
    public static int clearStuckVerifierPointers(int displayId) {
        return TOUCH_SESSION.clearStuckVerifierPointers(displayId);
    }

    /**
     * 精准抬起指定 displayId 与 contact 对应的在场触点槽，不干扰其他屏或其他归属（如活跃 PREVIEW）的在按手指；
     * 槽位已空时返回 true（幂等无操作），存在活跃槽位时沿其最后坐标补发 UP 并返回是否送达。
     */
    public static boolean releaseContact(int contact, int displayId) {
        TouchPointerSequence.Pointer active = TOUCH_SESSION.findActiveSlot(displayId, contact);
        if (active == null) {
            return true;
        }
        TouchResult result = TOUCH_SESSION.apply(
                TouchPointerSequence.Kind.Up,
                Math.round(active.getX()),
                Math.round(active.getY()),
                contact,
                displayId
        );
        return result == TouchResult.DELIVERED || result == TouchResult.NOOP;
    }

    private static void notifyTouchCallback(MotionEvent event, int index) {
        notifyDeliveredTouch(
                Math.round(event.getX(index)),
                Math.round(event.getY(index)),
                event.getActionMasked(),
                event.getPointerId(index)
        );
    }

    /** 仅在触控确认送达（含 shell 兜底成功）后上报预览反馈层，敏感输入期间静默。 */
    public static void notifyDeliveredTouch(int x, int y, int actionMasked, int pointerId) {
        ITouchEventCallback callback = touchCallback;
        if (callback == null || isSensitiveInput()) {
            return;
        }
        try {
            callback.onCallback(x, y, actionMasked, pointerId);
        } catch (RemoteException | RuntimeException e) {
            touchCallback = null;
            Ln.w(TAG + ": touch callback failed, clearing registration", e);
        }
    }

    /** 记录 shell 兜底执行结果，同步更新活跃后端标识与最后错误原因。 */
    public static void recordShellFallbackOutcome(boolean succeeded, String errorDetail) {
        if (succeeded) {
            activeTouchBackend.set(BACKEND_SHELL_FALLBACK);
        } else if (errorDetail != null && !errorDetail.isEmpty()) {
            lastRejectionReason.set(errorDetail);
        }
    }

    public static boolean isDisplayPresentForFallback(int displayId) {
        return displayId > 0 && isDisplayPresent(displayId);
    }

    public static int getConsecutiveDirectFailures() {
        return consecutiveDirectFailures.get();
    }

    public static boolean wasLastDirectFailureSecurityException() {
        return lastDirectFailureWasSecurityException.get();
    }

    /**
     * L4 受控重启目标应用后清理连续直注入失败计数与末次拒绝态，保留累计遥测计数且不触碰 Display #0。
     */
    public static void resetConsecutiveDirectFailures() {
        consecutiveDirectFailures.set(0);
        lastDirectFailureWasSecurityException.set(false);
        lastRejectionReason.set(null);
    }

    /** 虚拟屏重建/销毁时清空旧 displayId 的粘性兜底、连续失败计数与该屏本地槽位，绝不触碰 Display #0。 */
    public static void onVirtualDisplayReset() {
        onVirtualDisplayReset(Display.INVALID_DISPLAY);
    }

    public static void onVirtualDisplayReset(int releasedDisplayId) {
        if (releasedDisplayId > Display.DEFAULT_DISPLAY) {
            TOUCH_SESSION.clearDisplayState(releasedDisplayId);
        }
        ShellTouchFallback.clearStickyDisplay();
        consecutiveDirectFailures.set(0);
        lastDirectFailureWasSecurityException.set(false);
        activeTouchBackend.set(BACKEND_INJECT);
    }

    public static TouchDiagnostics getDiagnostics() {
        InputManager mgr = manager;
        long drops = directDropCount.get();
        long secExceptions = directSecurityExceptionCount.get();
        if (mgr != null) {
            drops = Math.max(drops, mgr.getInjectDropCount());
            secExceptions = Math.max(secExceptions, mgr.getSecurityExceptionCount());
        }
        String backend = activeTouchBackend.get();
        if (backend == null) {
            backend = BACKEND_INJECT;
        }
        return new TouchDiagnostics(
                backend,
                drops,
                secExceptions,
                consecutiveDirectFailures.get(),
                lastRejectionReason.get(),
                ShellTouchFallback.getAttemptCount(),
                ShellTouchFallback.getSuccessCount(),
                ShellTouchFallback.getFailureCount(),
                ShellTouchFallback.getRunAttemptCount(),
                ShellTouchFallback.getRunSuccessCount(),
                ShellTouchFallback.getLastOutcome(),
                ShellTouchFallback.getLastError(),
                ShellTouchFallback.hasStickyDisplay()
        );
    }

    @SuppressWarnings("BooleanMethodIsAlwaysInverted")
    private static boolean setDisplayId(InputEvent event, int displayId) {
        return displayBridge.setDisplayId(event, displayId);
    }

    private static boolean setDisplayIdDefault(InputEvent event, int displayId) {
        // KeyEvent 默认 INVALID_DISPLAY(-1)，不显式设置会被路由到当前焦点屏；反射不支持时主屏由 InputManager 回退放行
        return InputManager.setDisplayId(event, displayId);
    }

    private static int encodeAction(int masked, int index) {
        if (masked == TouchPointerSequence.ACTION_POINTER_DOWN
                || masked == TouchPointerSequence.ACTION_POINTER_UP) {
            return masked | (index << MotionEvent.ACTION_POINTER_INDEX_SHIFT);
        }
        return masked;
    }

    private static synchronized long nextMonotonicEventTime() {
        long now = SystemClock.uptimeMillis();
        if (now <= lastEventTimeMs) {
            now = lastEventTimeMs + 1L;
        }
        lastEventTimeMs = now;
        return now;
    }

    public static long getCancelFirstCount() {
        return cancelFirstCount.get();
    }

    public static boolean hasActiveSlot(int displayId, int contact) {
        return TOUCH_SESSION.hasActiveSlot(displayId, contact);
    }

    public static boolean hasActiveSlot(int contact) {
        return TOUCH_SESSION.hasActiveSlotAnyDisplay(contact);
    }

    public static synchronized void recordStreamEnded(int displayId) { streamEndTracker.recordEnded(displayId, SystemClock.uptimeMillis()); }

    public static synchronized long getMillisSinceStreamEnd(int displayId) { return streamEndTracker.elapsedMs(displayId, SystemClock.uptimeMillis()); }

    /** 原子查询：仅当该屏当前无任何活跃触点（即将开启新流 ACTION_DOWN）时返回距该屏上次流结束毫秒数，否则返回 -1 避免并发 TOCTOU。 */
    public static synchronized long getMillisSinceStreamEndIfIdle(int displayId) {
        return !TOUCH_SESSION.hasActiveContacts(displayId)
                ? streamEndTracker.elapsedMs(displayId, SystemClock.uptimeMillis())
                : -1L;
    }

    static synchronized void resetForTest() {
        TOUCH_SESSION.resetForTest();
        stuckPointerQuery = DEFAULT_STUCK_POINTER_QUERY;
        sdkIntProvider = DEFAULT_SDK_INT_PROVIDER;
        lastEventTimeMs = 0L;
        streamEndTracker.clear();
        synchronized (KEY_FAILURE_LOG_TIMES) {
            KEY_FAILURE_LOG_TIMES.clear();
        }
        LAST_INJECT_FAILURE_REASON.remove();
        LAST_INJECT_DISPATCHER_DROPPED.remove();
        directDropCount.set(0L);
        directSecurityExceptionCount.set(0L);
        cancelFirstCount.set(0L);
        consecutiveDirectFailures.set(0);
        lastDirectFailureWasSecurityException.set(false);
        lastRejectionReason.set(null);
        activeTouchBackend.set(BACKEND_INJECT);
        ShellTouchFallback.resetForTest();
        DisplayInputDiagRing.clear();
    }

    public static TouchResult down(int x, int y, int contact, int displayId) {
        return TOUCH_SESSION.apply(TouchPointerSequence.Kind.Down, x, y, contact, displayId);
    }

    public static TouchResult moveResult(int x, int y, int contact, int displayId) {
        return TOUCH_SESSION.apply(TouchPointerSequence.Kind.Move, x, y, contact, displayId);
    }

    public static TouchResult upResult(int x, int y, int contact, int displayId) {
        return TOUCH_SESSION.apply(TouchPointerSequence.Kind.Up, x, y, contact, displayId);
    }

    public static boolean move(int x, int y, int contact, int displayId) {
        return moveResult(x, y, contact, displayId) == TouchResult.DELIVERED;
    }

    public static boolean up(int x, int y, int contact, int displayId) {
        return upResult(x, y, contact, displayId) == TouchResult.DELIVERED;
    }

    public static boolean keyDown(int keyCode, int displayId) {
        return injectKey(KeyEvent.ACTION_DOWN, keyCode, displayId,
                InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH, "KEY_DOWN");
    }

    public static boolean keyUp(int keyCode, int displayId) {
        return injectKey(KeyEvent.ACTION_UP, keyCode, displayId,
                InputManager.INJECT_INPUT_EVENT_MODE_ASYNC, "KEY_UP");
    }

    private static boolean injectKey(int action, int keyCode, int displayId, int mode, String label) {
        LAST_INJECT_FAILURE_REASON.remove();
        LAST_INJECT_DISPATCHER_DROPPED.remove();
        long now = SystemClock.uptimeMillis();
        KeyEvent keyEvent = new KeyEvent(now, now, action, keyCode, 0);

        if (!setDisplayId(keyEvent, displayId)) {
            LAST_INJECT_FAILURE_REASON.set(InputManager.FAILURE_SET_DISPLAY_ID);
            DisplayInputDiagRing.recordTouchEvent(
                    TAG,
                    "key_set_display_failed",
                    displayId,
                    label,
                    DisplayInputDiagRing.NO_CONTACT,
                    DisplayInputDiagRing.NO_COORD,
                    DisplayInputDiagRing.NO_COORD,
                    InputManager.InjectionFailureKind.REFLECTION_ERROR.name(),
                    isSensitiveInput() ? "redacted" : InputManager.FAILURE_SET_DISPLAY_ID,
                    activeTouchBackend.get(),
                    DisplayInputDiagRing.NO_METRIC
            );
            logKeyFailure(keyEvent, displayId, mode, STAGE_SET_DISPLAY_ID, -1,
                    InputManager.InjectionFailureKind.REFLECTION_ERROR, InputManager.FAILURE_SET_DISPLAY_ID, label);
            return false;
        }
        long start = SystemClock.elapsedRealtimeNanos();
        InputManager mgr = getManager();
        boolean injected = mgr.injectInputEvent(keyEvent, mode);
        if (!injected) {
            InputManager.InjectionFailureKind failureKind = mgr.getLastFailureKind();
            String managerReason = mgr.getLastFailureReason();
            boolean secEx = failureKind == InputManager.InjectionFailureKind.SECURITY_EXCEPTION;
            if (secEx) {
                directSecurityExceptionCount.incrementAndGet();
                lastDirectFailureWasSecurityException.set(true);
            }
            if (managerReason != null && !managerReason.isEmpty()) {
                lastRejectionReason.set(managerReason);
                LAST_INJECT_FAILURE_REASON.set(managerReason);
            }
            String effectiveKeyReason = (managerReason != null && !managerReason.isEmpty())
                    ? managerReason
                    : InputManager.FAILURE_DISPATCHER_DROPPED;
            DisplayInputDiagRing.recordTouchEvent(
                    TAG,
                    secEx ? "key_security_exception" : "key_inject_failed",
                    displayId,
                    label,
                    DisplayInputDiagRing.NO_CONTACT,
                    DisplayInputDiagRing.NO_COORD,
                    DisplayInputDiagRing.NO_COORD,
                    failureKind == null ? "UNKNOWN" : failureKind.name(),
                    isSensitiveInput() ? "redacted" : effectiveKeyReason,
                    activeTouchBackend.get(),
                    DisplayInputDiagRing.NO_METRIC
            );
            logKeyFailure(keyEvent, displayId, mode, STAGE_INJECT, SystemClock.elapsedRealtimeNanos() - start,
                    failureKind, managerReason, label);
        }
        return injected;
    }

    /** 最后一个事件等目标窗口处理完才返回，紧接着的点击不能抢在文字送达之前；失败日志不带键码，能拼回原文 */
    public static boolean injectTextKeys(KeyEvent[] events, int displayId) {
        InputManager mgr = getManager();
        for (int i = 0; i < events.length; i++) {
            KeyEvent event = events[i];
            if (!setDisplayId(event, displayId)) {
                Ln.w(TAG + ": text key inject failed stage=" + STAGE_SET_DISPLAY_ID
                        + " index=" + i + "/" + events.length + " displayId=" + displayId);
                return false;
            }
            int mode = i == events.length - 1
                    ? InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH
                    : InputManager.INJECT_INPUT_EVENT_MODE_ASYNC;
            if (!mgr.injectInputEvent(event, mode)) {
                InputManager.InjectionFailureKind failureKind = mgr.getLastFailureKind();
                String managerReason = mgr.getLastFailureReason();
                if (failureKind == InputManager.InjectionFailureKind.SECURITY_EXCEPTION) {
                    directSecurityExceptionCount.incrementAndGet();
                    lastDirectFailureWasSecurityException.set(true);
                }
                if (managerReason != null && !managerReason.isEmpty()) {
                    lastRejectionReason.set(managerReason);
                }
                Ln.w(TAG + ": text key inject failed stage=" + STAGE_INJECT
                        + " index=" + i + "/" + events.length + " displayId=" + displayId
                        + " mode=" + injectModeName(mode)
                        + " failureKind=" + (failureKind == null ? "UNKNOWN" : failureKind.name())
                        + " reason=" + (managerReason == null ? "DISPATCHER_DROPPED" : managerReason)
                        + displaySnapshot(displayId));
                return false;
            }
        }
        return true;
    }

    private static void logPlanFailure(TouchPointerSequence.Step step, TouchPointerSequence.Kind kind,
                                       int x, int y, int contact, int displayId,
                                       List<TouchPointerSequence.Pointer> currentSlots) {
        Ln.w(TAG + ": touch plan failed"
                + " reason=" + step.getFailureReason()
                + " kind=" + kind
                + " contact=" + contact
                + " x=" + (isSensitiveInput() ? REDACTED : String.valueOf(x))
                + " y=" + (isSensitiveInput() ? REDACTED : String.valueOf(y))
                + " displayId=" + displayId
                + " slots=" + formatPointers(currentSlots));
    }

    /**
     * injectNanos 为 injectInputEvent 本身的耗时，没走到注入传 -1
     */
    private static void logTouchFailure(MotionEvent event, List<TouchPointerSequence.Pointer> pointers,
                                        int reportIndex, int displayId, int mode, String stage,
                                        long injectNanos, TouchResult result,
                                        InputManager.InjectionFailureKind failureKind,
                                        String reason, int consecutiveFailures) {
        Ln.w(TAG + ": touch inject failed"
                + " result=" + result
                + " stage=" + stage
                + " failureKind=" + (failureKind == null ? "UNKNOWN" : failureKind.name())
                + " reason=" + (reason == null ? "UNKNOWN" : reason)
                + " consecutive=" + consecutiveFailures
                + " backend=" + activeTouchBackend.get()
                + " action=" + actionName(event.getActionMasked())
                + " changingIndex=" + reportIndex
                + " displayId=" + displayId
                + " eventDisplayId=" + displayBridge.eventDisplayIdForLog(event)
                + " mode=" + injectModeName(mode)
                + elapsedSuffix(injectNanos)
                + " pointers=" + formatPointers(pointers)
                + " slots=" + formatPointers(TOUCH_SESSION.slotsSnapshot(displayId))
                + displaySnapshot(displayId));
    }

    private static void logKeyFailure(KeyEvent event, int displayId, int mode, String stage, long injectNanos,
                                      InputManager.InjectionFailureKind failureKind, String reason, String label) {
        if (isSensitiveInput()) {
            // 敏感输入（如解锁 PIN）节流且不记 keyCode，避免暴露数字与位数
            logKeyFailureRateLimited(displayId, label, reason);
            return;
        }
        Ln.w(TAG + ": key inject failed"
                + " stage=" + stage
                + " failureKind=" + (failureKind == null ? "UNKNOWN" : failureKind.name())
                + " reason=" + (reason == null || reason.isEmpty() ? InputManager.FAILURE_DISPATCHER_DROPPED : reason)
                + " action=" + (event.getAction() == KeyEvent.ACTION_DOWN ? "DOWN" : "UP")
                + " keyCode=" + event.getKeyCode()
                + " displayId=" + displayId
                + " eventDisplayId=" + displayBridge.eventDisplayIdForLog(event)
                + " mode=" + injectModeName(mode)
                + elapsedSuffix(injectNanos)
                + displaySnapshot(displayId));
    }

    private static void logKeyFailureRateLimited(int displayId, String label, String reason) {
        long now = SystemClock.uptimeMillis();
        String key = displayId + ":" + label;
        synchronized (KEY_FAILURE_LOG_TIMES) {
            Long last = KEY_FAILURE_LOG_TIMES.get(key);
            if (last != null && now - last < KEY_LOG_COOLDOWN_MS) {
                return;
            }
            KEY_FAILURE_LOG_TIMES.put(key, now);
        }
        Ln.w(TAG + ": display=" + displayId + " action=" + label + " inject failed reason="
                + (reason != null && !reason.isEmpty() ? reason : "unknown"));
    }

    /**
     * contact 是调用方的手指编号，pointerId 是发给系统的编号，两者已解耦，都要打出来
     */
    private static String formatPointers(List<TouchPointerSequence.Pointer> pointers) {
        boolean redact = isSensitiveInput();
        StringBuilder builder = new StringBuilder("[");
        for (int i = 0; i < pointers.size(); i++) {
            TouchPointerSequence.Pointer pointer = pointers.get(i);
            if (i > 0) {
                builder.append(',');
            }
            builder.append("contact=").append(pointer.getContact())
                    .append("/pointerId=").append(pointer.getPointerId());
            if (redact) {
                builder.append('@').append(REDACTED);
            } else {
                builder.append('@').append(pointer.getX())
                        .append(',').append(pointer.getY());
            }
        }
        return builder.append(']').toString();
    }

    /** 查不到 display 列表时按不在算，宁可报失败也不把通路故障当成点击被吞 */
    private static boolean isDisplayPresent(int displayId) {
        return displayBridge.isDisplayPresent(displayId);
    }

    private static boolean isDisplayPresentDefault(int displayId) {
        if (displayId == 0) {
            return true;
        }
        try {
            for (int id : ServiceManager.getDisplayManager().getDisplayIds()) {
                if (id == displayId) {
                    return true;
                }
            }
        } catch (RuntimeException | AssertionError e) {
            Ln.w(TAG + ": getDisplayIds failed: " + e.getClass().getSimpleName());
        }
        return false;
    }

    /**
     * 虚拟屏被系统回收后注入必然失败，失败时记下此刻还有哪些 display；目标不在列表里就不再查详情，
     * 免得 getDisplayInfo 拿到 null 后退到 dumpsys
     */
    private static String displaySnapshot(int displayId) {
        return displayBridge.displaySnapshot(displayId);
    }

    private static String displaySnapshotDefault(int displayId) {
        int[] ids;
        try {
            ids = ServiceManager.getDisplayManager().getDisplayIds();
        } catch (RuntimeException | AssertionError e) {
            return " displays=unavailable:" + e.getClass().getSimpleName();
        }
        StringBuilder builder = new StringBuilder(" displays=[");
        boolean present = false;
        for (int i = 0; i < ids.length; i++) {
            if (i > 0) {
                builder.append(',');
            }
            builder.append(ids[i]);
            if (ids[i] == displayId) {
                builder.append('*');
                present = true;
            }
        }
        builder.append(']');
        if (!present) {
            return builder.append(" target=missing").toString();
        }
        DisplayInfo info;
        try {
            info = ServiceManager.getDisplayManager().getDisplayInfo(displayId);
        } catch (RuntimeException | AssertionError e) {
            return builder.append(" target=unavailable:").append(e.getClass().getSimpleName()).toString();
        }
        if (info == null) {
            return builder.append(" target=missing").toString();
        }
        return builder.append(" target=").append(info.size().width()).append('x').append(info.size().height())
                .append(" rotation=").append(info.rotation())
                .append(" layerStack=").append(info.layerStack())
                .append(" flags=0x").append(Integer.toHexString(info.flags()))
                .append(" dpi=").append(info.dpi())
                .append(" uniqueId=").append(info.uniqueId())
                .toString();
    }

    private static String actionName(int m) {
        switch (m) {
            case MotionEvent.ACTION_DOWN: return "DOWN";
            case MotionEvent.ACTION_UP: return "UP";
            case MotionEvent.ACTION_MOVE: return "MOVE";
            case MotionEvent.ACTION_CANCEL: return "CANCEL";
            case MotionEvent.ACTION_POINTER_DOWN: return "POINTER_DOWN";
            case MotionEvent.ACTION_POINTER_UP: return "POINTER_UP";
            default: return "UNKNOWN_" + m;
        }
    }
    private static String injectModeName(int m) {
        if (m == InputManager.INJECT_INPUT_EVENT_MODE_ASYNC) return "ASYNC";
        if (m == InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_RESULT) return "WAIT_FOR_RESULT";
        if (m == InputManager.INJECT_INPUT_EVENT_MODE_WAIT_FOR_FINISH) return "WAIT_FOR_FINISH";
        return "UNKNOWN_" + m;
    }
    private static String elapsedSuffix(long nanos) {
        return nanos < 0 ? "" : String.format(Locale.US, " elapsedMs=%.1f", nanos / 1_000_000.0);
    }
}
