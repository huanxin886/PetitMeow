package com.aliothmoon.maafw.bridge;


import android.content.pm.PackageInfo;
import android.os.SystemClock;
import android.view.MotionEvent;

import com.aliothmoon.maafw.config.GameServerPackageResolver;
import com.aliothmoon.maafw.remote.internal.ActivityUtils;
import com.aliothmoon.maafw.remote.internal.FrameHealthVerdict;
import com.aliothmoon.maafw.remote.internal.GameFpsMonitor;
import com.aliothmoon.maafw.remote.internal.InputLeaseManager;
import com.aliothmoon.maafw.remote.internal.InputLeaseToken;
import com.aliothmoon.maafw.remote.internal.LaunchPinOutcome;
import com.aliothmoon.maafw.remote.internal.PrimaryDisplayManager;
import com.aliothmoon.maafw.remote.internal.ProcessLiveness;
import com.aliothmoon.maafw.remote.internal.StaleFrameGuard;
import com.aliothmoon.maafw.remote.internal.BackgroundDisplay;
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager;
import com.aliothmoon.maafw.third.FakeContext;
import com.aliothmoon.maafw.third.Ln;

import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicLong;

import timber.log.Timber;

/**
 * upcall driver
 */
public final class DriverClass {

    private static final String TAG = "DriverClass";
    private static final int FRAME_WAIT_TIMEOUT_MS = 5000;
    private static final int FRAME_WAIT_INTERVAL_MS = 50;

    /** 无障碍写文本前拿它校验焦点输入框属于谁，免得写进别的应用 */
    private static volatile String targetPackage;
    /** 与 RemoteServiceImpl 共享的按 contact 触控租约表，用于登记自动任务低位槽隔离预览手操 */
    private static volatile InputLeaseManager inputLeaseManager;
    /** 可选自动化运行态门控（由 RemoteServiceImpl 绑定），停机或请求停止后禁止 shellFallback touchUp 补发新点击 */
    public interface AutomationRunningChecker {
        boolean isAutomationActive();
    }
    /** 虚拟屏直注入出现异常丢弃（如多指摇杆丢包）时的轻量异步通知回调。 */
    public interface InputAnomalyListener {
        void onInputAnomaly(int displayId, String reason);
    }
    private static volatile AutomationRunningChecker automationRunningChecker;
    private static volatile InputAnomalyListener inputAnomalyListener;
    /** 每次自动化停机/撤销触控时递增，用于使在途 shellFallback 手势即时失效 */
    private static final AtomicLong automationAbortEpoch = new AtomicLong(0L);
    /** 虚拟屏（displayId > 0）自动化触控确认送达的累计计数，供静默无响应检测器观测。 */
    private static final AtomicLong virtualDisplayDeliveredTouchCount = new AtomicLong(0L);
    /** 最近一次 startApp 观测到的首帧耗时（ms）；未启动或超时为 -1。 */
    private static volatile long lastAppStartFirstFrameMs = -1L;
    /** 最近一次 startApp 的结构化英文 ASCII 结果码，供 AIDL #132 诊断读取。 */
    private static volatile String lastAppStartOutcome = "";

    /** Per-contact gesture attempt ledger so dropped DOWN never masquerades as a delivered swipe. */
    private static final class TouchAttempt {
        boolean acceptedDown;
        volatile boolean failed;
        boolean shellFallback;
        boolean allowStickyFallback;
        long downUptimeMs;
        long abortEpoch;
        int startX;
        int startY;
        int lastX;
        int lastY;
        int acceptedMoves;
        InputLeaseToken lease;
    }

    private static final ConcurrentHashMap<Integer, TouchAttempt> attempts = new ConcurrentHashMap<>();

    public static void setInputLeaseManager(InputLeaseManager manager) {
        inputLeaseManager = manager;
    }

    public static void setAutomationRunningChecker(AutomationRunningChecker checker) {
        automationRunningChecker = checker;
    }

    public static void setInputAnomalyListener(InputAnomalyListener listener) {
        inputAnomalyListener = listener;
    }

    public static long getVirtualDisplayDeliveredTouchCount() {
        return virtualDisplayDeliveredTouchCount.get();
    }

    public static long getLastAppStartFirstFrameMs() {
        return lastAppStartFirstFrameMs;
    }

    public static String getLastAppStartOutcome() {
        String outcome = lastAppStartOutcome;
        return outcome == null ? "" : outcome;
    }

    private static void notifyInputAnomaly(int displayId, String reason) {
        if (displayId <= 0) {
            return;
        }
        InputAnomalyListener listener = inputAnomalyListener;
        if (listener == null) {
            return;
        }
        try {
            listener.onInputAnomaly(displayId, reason);
        } catch (RuntimeException e) {
            Ln.w(TAG + ": inputAnomalyListener failed: " + e.getMessage());
        }
    }

    /**
     * 自动化停控或触控清理时立即作废所有在途触控尝试，防止迟到的 shellFallback touchUp
     * 在停机后补发一次全新的 dispatchTap / dispatchSwipe。
     */
    public static void abortPendingAutomationAttempts() {
        automationAbortEpoch.incrementAndGet();
        for (TouchAttempt pending : attempts.values()) {
            pending.failed = true;
        }
    }

    private static boolean isAutomationStopped() {
        AutomationRunningChecker checker = automationRunningChecker;
        return checker != null && !checker.isAutomationActive();
    }

    static void resetForTest() {
        attempts.clear();
        inputLeaseManager = null;
        automationRunningChecker = null;
        inputAnomalyListener = null;
        automationAbortEpoch.set(0L);
        virtualDisplayDeliveredTouchCount.set(0L);
        lastAppStartFirstFrameMs = -1L;
        lastAppStartOutcome = "";
        InputControlUtils.resetForTest();
    }

    private DriverClass() {
    }

    public static boolean startApp(String packageName, int displayId, boolean forceStop) {
        String launchSpec = GameServerPackageResolver.resolveLaunchTarget(packageName == null ? "" : packageName);
        if (launchSpec.isEmpty()) {
            launchSpec = packageName == null ? "" : packageName.trim();
        }
        Ln.i(TAG + String.format(Locale.US, ": startApp spec=%s displayId=%d forceStop=%b", launchSpec, displayId, forceStop));
        logTargetAppInfo(launchSpec, displayId, forceStop);
        String target = ActivityUtils.packageNameOf(launchSpec);
        targetPackage = target;
        lastAppStartFirstFrameMs = -1L;
        if (displayId == PrimaryDisplayManager.DISPLAY_ID) {
            ActivityUtils.AppStartResult primaryResult = ActivityUtils.startAppOnPrimaryDisplayDetailed(
                    launchSpec,
                    forceStop,
                    BackgroundDisplay.INSTANCE.displayId()
            );
            if (primaryResult == ActivityUtils.AppStartResult.STARTED) {
                lastAppStartOutcome = "primary_ok";
                return true;
            }
            if (primaryResult == ActivityUtils.AppStartResult.PACKAGE_NOT_FOUND) {
                lastAppStartOutcome = "package_not_found";
                DisplayInputDiagRing.recordFrameGuardEvent(
                        TAG,
                        "app_start_failed",
                        displayId,
                        "PACKAGE_NOT_FOUND",
                        "APP_START_PACKAGE_NOT_FOUND",
                        null,
                        "failed",
                        DisplayInputDiagRing.NO_FRAME_ID,
                        DisplayInputDiagRing.NO_METRIC,
                        DisplayInputDiagRing.NO_METRIC,
                        "launch_intent_not_found"
                );
            } else {
                lastAppStartOutcome = "primary_failed";
                DisplayInputDiagRing.recordFrameGuardEvent(
                        TAG,
                        "app_start_failed",
                        displayId,
                        "START_FAILED",
                        "APP_START_ACTIVITY_FAILED",
                        null,
                        "failed",
                        DisplayInputDiagRing.NO_FRAME_ID,
                        DisplayInputDiagRing.NO_METRIC,
                        DisplayInputDiagRing.NO_METRIC,
                        "start_activity_returned_false"
                );
            }
            return false;
        }
        StaleFrameGuard.INSTANCE.markAppLaunchStarted();
        ActivityUtils.AppStartResult startResult = ActivityUtils.startAppDetailed(launchSpec, displayId, forceStop, true);
        if (startResult != ActivityUtils.AppStartResult.STARTED) {
            boolean packageNotFound = startResult == ActivityUtils.AppStartResult.PACKAGE_NOT_FOUND;
            lastAppStartOutcome = packageNotFound ? "package_not_found" : "start_activity_failed";
            DisplayInputDiagRing.recordFrameGuardEvent(
                    TAG,
                    "app_start_failed",
                    displayId,
                    packageNotFound ? "PACKAGE_NOT_FOUND" : "START_FAILED",
                    packageNotFound ? "APP_START_PACKAGE_NOT_FOUND" : "APP_START_ACTIVITY_FAILED",
                    null,
                    "failed",
                    DisplayInputDiagRing.NO_FRAME_ID,
                    DisplayInputDiagRing.NO_METRIC,
                    DisplayInputDiagRing.NO_METRIC,
                    packageNotFound ? "launch_intent_not_found" : "start_activity_returned_false"
            );
            return false;
        }
        // 部分 ROM（如 One UI）会把游戏从虚拟屏挪回主屏，启动后在 6s 短窗内做严格入屏与进程存活握手；
        // 确认未拉起/进程已死亡或拉回失败时诚实返回 false，避免对着空虚拟屏空转
        LaunchPinOutcome pin = ActivityUtils.ensureAppOnDisplayStrict(target, displayId);
        if (!pin.getOk()) {
            String statusCode = pin.getStatus().name();
            lastAppStartOutcome = "pin_failed_" + statusCode.toLowerCase(Locale.US);
            Ln.e(TAG + ": " + target + " strict pin failed on display " + displayId
                    + " status=" + statusCode + " liveness=" + pin.getProcessLiveness()
                    + " detail=" + pin.getDetail());
            DisplayInputDiagRing.recordFrameGuardEvent(
                    TAG,
                    "app_start_pin_failed",
                    displayId,
                    statusCode,
                    "APP_START_PIN_FAILED",
                    null,
                    "failed",
                    DisplayInputDiagRing.NO_FRAME_ID,
                    DisplayInputDiagRing.NO_METRIC,
                    DisplayInputDiagRing.NO_METRIC,
                    pin.getDetail()
            );
            return false;
        }
        // 到这里任务已确认在目标屏（或低版本已确认进程存活）；补做排除最近任务
        ActivityUtils.excludeFromRecents(target, displayId);

        long firstFrameMs = awaitFirstFrame();
        lastAppStartFirstFrameMs = firstFrameMs;
        if (firstFrameMs < 0L) {
            // 首帧等待 5s 超时后二次复核进程存活：若刚拉起即崩溃则诚实报失败，存活则交由上层 PetitStartGame 继续等待冷启开屏
            ProcessLiveness livenessAfterTimeout = ProcessLiveness.Companion.probe(target);
            if (livenessAfterTimeout == ProcessLiveness.DEAD) {
                lastAppStartOutcome = "first_frame_timeout_process_dead";
                Ln.e(TAG + ": " + target + " died before first frame on display " + displayId);
                DisplayInputDiagRing.recordFrameGuardEvent(
                        TAG,
                        "app_start_failed",
                        displayId,
                        "PROCESS_DEAD",
                        "APP_START_PROCESS_DEAD",
                        null,
                        "failed",
                        DisplayInputDiagRing.NO_FRAME_ID,
                        DisplayInputDiagRing.NO_METRIC,
                        DisplayInputDiagRing.NO_METRIC,
                        "first_frame_timeout_process_dead"
                );
                return false;
            }
            lastAppStartOutcome = "ok_first_frame_timeout";
            DisplayInputDiagRing.recordFrameGuardEvent(
                    TAG,
                    "app_start_first_frame_timeout",
                    displayId,
                    pin.getStatus().name(),
                    null,
                    null,
                    "timeout_alive",
                    DisplayInputDiagRing.NO_FRAME_ID,
                    DisplayInputDiagRing.NO_METRIC,
                    DisplayInputDiagRing.NO_METRIC,
                    "first_frame_timeout_process_" + livenessAfterTimeout.name().toLowerCase(Locale.US)
            );
        } else {
            lastAppStartOutcome = "ok";
            DisplayInputDiagRing.recordFrameGuardEvent(
                    TAG,
                    "app_start_ok",
                    displayId,
                    pin.getStatus().name(),
                    null,
                    null,
                    "ok",
                    DisplayInputDiagRing.NO_FRAME_ID,
                    DisplayInputDiagRing.NO_METRIC,
                    DisplayInputDiagRing.NO_METRIC,
                    "first_frame_ms=" + firstFrameMs
            );
        }
        GameFpsMonitor.start(target);
        return true;
    }

    public static boolean inputText(byte[] utf8, int displayId) {
        if (isBusinessInputBlocked(displayId, "inputText")) {
            return false;
        }
        return TextInputDispatcher.input(new String(utf8, StandardCharsets.UTF_8), displayId, targetPackage);
    }

    /** 过期帧/错屏/持续白屏期间阻断虚拟屏业务输入；主屏及抬手/取消清理路径永不阻断。 */
    private static boolean isBusinessInputBlocked(int displayId, String action) {
        if (displayId == PrimaryDisplayManager.DISPLAY_ID) {
            return false;
        }
        if (StaleFrameGuard.INSTANCE.isBusinessInputAllowed()) {
            return false;
        }
        FrameHealthVerdict verdict = StaleFrameGuard.INSTANCE.latestVerdict();
        String reason = verdict == null ? "stale_frame" : (verdict.getStatus() + "/" + verdict.getErrorCode());
        Ln.w(TAG + ": " + action + " blocked by StaleFrameGuard (" + reason + ") display=" + displayId);
        DisplayInputDiagRing.recordTouchEvent(
                TAG,
                "touch_blocked",
                displayId,
                action,
                DisplayInputDiagRing.NO_CONTACT,
                DisplayInputDiagRing.NO_COORD,
                DisplayInputDiagRing.NO_COORD,
                "STALE_FRAME_GUARD",
                reason,
                InputControlUtils.getDiagnostics().backend,
                DisplayInputDiagRing.NO_METRIC
        );
        return true;
    }

    public static boolean stopApp(String packageName, int displayId) {
        Ln.i(TAG + String.format(Locale.US, ": stopApp %s displayId=%d", packageName, displayId));
        return ActivityUtils.forceStop(packageName, displayId);
    }

    private static void logTargetAppInfo(String rawSpec, int displayId, boolean forceStop) {
        String context = " displayId=" + displayId + " forceStop=" + forceStop;
        try {
            String target = ActivityUtils.packageNameOf(rawSpec);
            PackageInfo info = FakeContext.get().getPackageManager().getPackageInfo(target, 0);
            Ln.i(TAG + ": target app spec=" + rawSpec + " package=" + target
                    + " version=" + info.versionName + " (" + info.getLongVersionCode() + ")"
                    + " uid=" + (info.applicationInfo == null ? "unknown" : info.applicationInfo.uid)
                    + context);
        } catch (Throwable e) {
            Ln.w(TAG + ": target app info unavailable spec=" + rawSpec + context, e);
        }
    }

    private static long awaitFirstFrame() {
        long baseline = NativeBridgeLib.getFrameCount();
        long startedAtMs = SystemClock.elapsedRealtime();
        int elapsed = 0;
        while (NativeBridgeLib.getFrameCount() <= baseline && elapsed < FRAME_WAIT_TIMEOUT_MS) {
            try {
                Thread.sleep(FRAME_WAIT_INTERVAL_MS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return -1L;
            }
            elapsed += FRAME_WAIT_INTERVAL_MS;
        }
        if (NativeBridgeLib.getFrameCount() > baseline) {
            long firstFrameMs = Math.max(0L, SystemClock.elapsedRealtime() - startedAtMs);
            Ln.i(TAG + ": awaitFirstFrame observed new frame in " + firstFrameMs + "ms");
            return firstFrameMs;
        }
        Ln.w(TAG + ": awaitFirstFrame timed out after " + FRAME_WAIT_TIMEOUT_MS + "ms");
        return -1L;
    }

    /* 热路径：一次 Swipe / MultiSwipe 会连发几十次。坐标由框架记，这里不打日志 */

    /**
     * Retry a single transient DROPPED DOWN after 40ms; if still DROPPED or FAILED, switch to
     * bounded virtual-display shell fallback only when INJECT_EVENTS is denied or consecutive drops
     * cross the fallback threshold, and otherwise return false honestly.
     */
    public static boolean touchDown(int x, int y, int contact, int displayId) {
        if (isBusinessInputBlocked(displayId, "touchDown")) {
            TouchAttempt blocked = new TouchAttempt();
            blocked.startX = x;
            blocked.startY = y;
            blocked.lastX = x;
            blocked.lastY = y;
            blocked.abortEpoch = automationAbortEpoch.get();
            blocked.acceptedDown = false;
            blocked.failed = true;
            attempts.put(contact, blocked);
            return false;
        }
        // 在登记 attempts 与申请 InputLease 之前原子检查空槽流重置间隔：
        // 1. 仅当同锁下无活跃触点（即将新开 ACTION_DOWN）时补齐缺失差值；并发多指 0ms 瞬发；
        // 2. 上游 C++ TouchGuard 已等够时此处补睡严格为 0ms（零叠加）；
        // 3. 补睡期尚未占用 attempts/lease，若期间发生急停或撤销立即返回 false，零竞态零泄露。
        if (!isAutomationStopped()) {
            long sinceStreamEnd = InputControlUtils.getMillisSinceStreamEndIfIdle(displayId);
            if (sinceStreamEnd >= 0L) {
                float fps = GameFpsMonitor.currentFps();
                long gapPad = TapHoldPolicy.streamResetPadMs(sinceStreamEnd, fps);
                if (gapPad > 0L) {
                    long preSleepEpoch = automationAbortEpoch.get();
                    SystemClock.sleep(gapPad);
                    if (preSleepEpoch != automationAbortEpoch.get()
                            || isAutomationStopped()
                            || isBusinessInputBlocked(displayId, "touchDown")) {
                        return false;
                    }
                }
            }
        }
        TouchAttempt attempt = new TouchAttempt();
        attempt.startX = x;
        attempt.startY = y;
        attempt.lastX = x;
        attempt.lastY = y;
        attempt.abortEpoch = automationAbortEpoch.get();
        attempts.put(contact, attempt);
        InputLeaseManager leaseMgr = inputLeaseManager;
        InputLeaseToken lease = null;
        if (leaseMgr != null) {
            lease = leaseMgr.tryAcquireAutomationContact(contact);
            if (lease == null) {
                attempt.acceptedDown = false;
                attempt.failed = true;
                String owner = String.valueOf(leaseMgr.activeOwnerOf(contact));
                Ln.w(TAG + String.format(Locale.US,
                        ": touchDown rejected by InputLease contact=%d owner=%s display=%d",
                        contact, owner, displayId));
                recordDriverTouchDiag(
                        "touch_down_lease_rejected",
                        displayId,
                        "DOWN",
                        contact,
                        x,
                        y,
                        "INPUT_LEASE",
                        "owner=" + owner,
                        InputControlUtils.getDiagnostics().backend,
                        DisplayInputDiagRing.NO_METRIC
                );
                return false;
            }
            attempt.lease = lease;
        }
        // 已确认本虚拟屏直注入失效并进入粘性兜底时，单指直接走 shell 兜底，避免每次再白撞一次 IPC 失败
        if (displayId > 0 && contact == 0 && ShellTouchFallback.isStickyForDisplay(displayId)) {
            if (isAutomationStopped() || !InputControlUtils.isDisplayPresentForFallback(displayId)) {
                attempt.acceptedDown = false;
                attempt.failed = true;
                if (leaseMgr != null && lease != null) {
                    leaseMgr.release(lease);
                    attempt.lease = null;
                }
                recordDriverTouchDiag(
                        "touch_down_shell_aborted",
                        displayId,
                        "DOWN",
                        contact,
                        x,
                        y,
                        "SHELL_FALLBACK_ABORTED",
                        isAutomationStopped() ? "automation_stopped" : "display_not_present",
                        InputControlUtils.BACKEND_SHELL_FALLBACK,
                        DisplayInputDiagRing.NO_METRIC
                );
                return false;
            }
            attempt.acceptedDown = true;
            attempt.shellFallback = true;
            attempt.allowStickyFallback = true;
            attempt.downUptimeMs = SystemClock.uptimeMillis();
            return true;
        }
        InputControlUtils.TouchResult result = InputControlUtils.down(x, y, contact, displayId);
        // SecurityException("INJECT_EVENTS") 属于确定性权限拒绝，不再白等 40ms 重试直注入
        if (result == InputControlUtils.TouchResult.DROPPED
                && !InputControlUtils.wasLastDirectFailureSecurityException()) {
            SystemClock.sleep(40);
            result = InputControlUtils.down(x, y, contact, displayId);
        }
        if (result == InputControlUtils.TouchResult.DELIVERED && InputControlUtils.hasActiveSlot(displayId, contact)) {
            attempt.acceptedDown = true;
            attempt.downUptimeMs = SystemClock.uptimeMillis();
            return true;
        }
        boolean secEx = InputControlUtils.wasLastDirectFailureSecurityException();
        int consecutive = InputControlUtils.getConsecutiveDirectFailures();
        if (result == InputControlUtils.TouchResult.DROPPED && displayId > 0 && !secEx
                && (contact > 0 || consecutive >= 2)) {
            notifyInputAnomaly(displayId, "direct_touch_down_dropped_c" + contact + "_n" + consecutive);
        }
        if (result == InputControlUtils.TouchResult.DROPPED
                && contact == 0
                && !isAutomationStopped()
                && ShellTouchFallback.shouldFallbackOnDirectFailure(displayId, secEx, consecutive)) {
            attempt.acceptedDown = true;
            attempt.shellFallback = true;
            // 仅 INJECT_EVENTS 权限拒绝允许锁定粘性，普通 DROPPED 仅做单次非粘性兜底，绝不污染预览手操
            attempt.allowStickyFallback = secEx;
            attempt.downUptimeMs = SystemClock.uptimeMillis();
            String rejectionReason = InputControlUtils.getDiagnostics().lastRejectionReason;
            Ln.w(TAG + String.format(Locale.US,
                    ": touchDown switched to shell fallback contact=%d at=(%d,%d) display=%d reason=%s consecutive=%d stickyEligible=%b",
                    contact, x, y, displayId,
                    rejectionReason, consecutive, secEx));
            recordDriverTouchDiag(
                    "touch_down_shell_fallback",
                    displayId,
                    "DOWN",
                    contact,
                    x,
                    y,
                    secEx ? "SECURITY_EXCEPTION" : result.name(),
                    rejectionReason,
                    InputControlUtils.BACKEND_SHELL_FALLBACK,
                    consecutive
            );
            return true;
        }
        attempt.acceptedDown = false;
        attempt.failed = true;
        if (leaseMgr != null && lease != null) {
            leaseMgr.release(lease);
            attempt.lease = null;
        }
        InputControlUtils.TouchDiagnostics diag = InputControlUtils.getDiagnostics();
        Ln.w(TAG + String.format(Locale.US,
                ": touchDown not delivered contact=%d at=(%d,%d) result=%s reason=%s consecutive=%d display=%d",
                contact, x, y, result.name(),
                diag.lastRejectionReason, consecutive, displayId));
        recordDriverTouchDiag(
                "touch_down_failed",
                displayId,
                "DOWN",
                contact,
                x,
                y,
                result.name(),
                diag.lastRejectionReason,
                diag.backend,
                consecutive
        );
        return false;
    }

    public static boolean touchMove(int x, int y, int contact, int displayId) {
        TouchAttempt attempt = attempts.get(contact);
        if (isBusinessInputBlocked(displayId, "touchMove")) {
            if (attempt != null) {
                attempt.failed = true;
            }
            return false;
        }
        if (attempt == null) {
            // Preserve legacy no-DOWN hover move compatibility when no attempt is active.
            InputControlUtils.TouchResult hover = InputControlUtils.moveResult(x, y, contact, displayId);
            boolean ok = hover == InputControlUtils.TouchResult.DELIVERED || hover == InputControlUtils.TouchResult.NOOP;
            if (!ok) {
                InputControlUtils.TouchDiagnostics diag = InputControlUtils.getDiagnostics();
                recordDriverTouchDiag(
                        "touch_move_failed",
                        displayId,
                        "MOVE",
                        contact,
                        x,
                        y,
                        hover.name(),
                        diag.lastRejectionReason,
                        diag.backend,
                        InputControlUtils.getConsecutiveDirectFailures()
                );
            }
            return ok;
        }
        if (attempt.shellFallback) {
            if (attempt.failed || !attempt.acceptedDown) {
                attempt.failed = true;
                return false;
            }
            attempt.lastX = x;
            attempt.lastY = y;
            attempt.acceptedMoves++;
            return true;
        }
        if (attempt.failed || !attempt.acceptedDown || !InputControlUtils.hasActiveSlot(displayId, contact)) {
            attempt.failed = true;
            return false;
        }
        InputControlUtils.TouchResult result = InputControlUtils.moveResult(x, y, contact, displayId);
        if (result == InputControlUtils.TouchResult.DELIVERED) {
            attempt.lastX = x;
            attempt.lastY = y;
            attempt.acceptedMoves++;
            return true;
        }
        if (result == InputControlUtils.TouchResult.DROPPED
                && displayId > 0
                && !InputControlUtils.wasLastDirectFailureSecurityException()
                && (contact > 0 || InputControlUtils.getConsecutiveDirectFailures() >= 2)) {
            notifyInputAnomaly(displayId, "direct_touch_move_dropped_c" + contact);
        }
        InputControlUtils.TouchDiagnostics moveDiag = InputControlUtils.getDiagnostics();
        recordDriverTouchDiag(
                "touch_move_failed",
                displayId,
                "MOVE",
                contact,
                x,
                y,
                result.name(),
                moveDiag.lastRejectionReason,
                moveDiag.backend,
                InputControlUtils.getConsecutiveDirectFailures()
        );
        attempt.failed = true;
        return false;
    }

    /**
     * Pad hold duration before lift and emit the touchUp log strictly after InputControlUtils.upResult
     * or shell fallback returns.
     */
    public static boolean touchUp(int x, int y, int contact, int displayId) {
        TouchAttempt attempt = attempts.remove(contact);
        InputLeaseManager leaseMgr = inputLeaseManager;
        try {
            if (attempt == null) {
                // Preserve bare UP compatibility when no prior touchDown attempt exists.
                InputControlUtils.TouchResult bare = InputControlUtils.upResult(x, y, contact, displayId);
                boolean ok = bare == InputControlUtils.TouchResult.DELIVERED || bare == InputControlUtils.TouchResult.NOOP;
                if (!ok) {
                    InputControlUtils.TouchDiagnostics diag = InputControlUtils.getDiagnostics();
                    recordDriverTouchDiag(
                            "touch_up_failed",
                            displayId,
                            "UP",
                            contact,
                            x,
                            y,
                            bare.name(),
                            diag.lastRejectionReason,
                            diag.backend,
                            InputControlUtils.getConsecutiveDirectFailures()
                    );
                }
                return ok;
            }
            if (!attempt.acceptedDown) {
                return false;
            }
            // MaaControllerPostTouchUp 不带坐标，bridge_input 透传 (0,0) 占位；
            // 若直接以 (0,0) 注入 ACTION_UP，TouchPointerSequence 会把抬手点覆盖到屏幕左上角，
            // 导致拖入取消按钮「✕」(1218,336) 松手时被 Unity 判为移出取消区而误抛空竿。
            int upX = (x == 0 && y == 0) ? attempt.lastX : x;
            int upY = (x == 0 && y == 0) ? attempt.lastY : y;
            if (attempt.shellFallback) {
                boolean epochRevoked = attempt.abortEpoch != automationAbortEpoch.get();
                boolean leaseRevoked = leaseMgr != null
                        && (attempt.lease == null || !leaseMgr.isActive(attempt.lease));
                boolean automationStopped = isAutomationStopped();
                if (attempt.failed || epochRevoked || leaseRevoked || automationStopped
                        || isBusinessInputBlocked(displayId, "touchUp")) {
                    Ln.w(TAG + String.format(Locale.US,
                            ": touchUp shell_fallback aborted contact=%d failed=%b epochRevoked=%b leaseRevoked=%b automationStopped=%b display=%d",
                            contact, attempt.failed, epochRevoked, leaseRevoked, automationStopped, displayId));
                    recordDriverTouchDiag(
                            "touch_up_shell_aborted",
                            displayId,
                            "UP",
                            contact,
                            upX,
                            upY,
                            "SHELL_FALLBACK_ABORTED",
                            "failed=" + attempt.failed + ",epoch=" + epochRevoked
                                    + ",lease=" + leaseRevoked + ",stopped=" + automationStopped,
                            InputControlUtils.BACKEND_SHELL_FALLBACK,
                            DisplayInputDiagRing.NO_METRIC
                    );
                    return false;
                }
                long held = Math.max(0L, SystemClock.uptimeMillis() - attempt.downUptimeMs);
                VirtualDisplayManager.DisplayConfig cfg = BackgroundDisplay.INSTANCE.config();
                VirtualDisplayManager.DisplayConfirmationResult confirm = BackgroundDisplay.INSTANCE.lastConfirmation();
                int maxW = (confirm != null && confirm.getActualWidth() > 0)
                        ? confirm.getActualWidth()
                        : (cfg != null ? cfg.getWidth() : 0);
                int maxH = (confirm != null && confirm.getActualHeight() > 0)
                        ? confirm.getActualHeight()
                        : (cfg != null ? cfg.getHeight() : 0);
                boolean swipe = attempt.acceptedMoves > 0 || attempt.startX != upX || attempt.startY != upY;
                boolean delivered = swipe
                        ? ShellTouchFallback.dispatchSwipe(
                                displayId, attempt.startX, attempt.startY, upX, upY, held, maxW, maxH,
                                attempt.allowStickyFallback)
                        : ShellTouchFallback.dispatchTap(
                                displayId, upX, upY, held, maxW, maxH, attempt.allowStickyFallback);
                if (delivered) {
                    int clampedX = ShellTouchFallback.clampCoord(upX, maxW);
                    int clampedY = ShellTouchFallback.clampCoord(upY, maxH);
                    InputControlUtils.recordStreamEnded(displayId);
                    InputControlUtils.notifyDeliveredTouch(clampedX, clampedY, MotionEvent.ACTION_DOWN, 0);
                    InputControlUtils.notifyDeliveredTouch(clampedX, clampedY, MotionEvent.ACTION_UP, 0);
                } else {
                    recordDriverTouchDiag(
                            "touch_up_shell_failed",
                            displayId,
                            swipe ? "SWIPE_UP" : "TAP_UP",
                            contact,
                            upX,
                            upY,
                            "SHELL_FALLBACK_FAILED",
                            extractDiagErrorCodePrefix(InputControlUtils.getDiagnostics().lastShellFallbackError),
                            InputControlUtils.BACKEND_SHELL_FALLBACK,
                            DisplayInputDiagRing.NO_METRIC
                    );
                }
                Ln.i(TAG + String.format(Locale.US,
                        ": touchUp %s backend=shell_fallback contact=%d at=(%d,%d) held=%dms display=%d delivered=%b moves=%d",
                        swipe ? "swipe" : "tap", contact, upX, upY, held, displayId, delivered, attempt.acceptedMoves));
                boolean ok = delivered && !attempt.failed;
                if (ok && displayId > 0) {
                    virtualDisplayDeliveredTouchCount.incrementAndGet();
                }
                return ok;
            }
            long held = SystemClock.uptimeMillis() - attempt.downUptimeMs;
            float fps = GameFpsMonitor.currentFps();
            long minHold = TapHoldPolicy.minHoldMs(fps);
            long pad = TapHoldPolicy.padMs(held, fps);
            if (pad > 0) {
                SystemClock.sleep(pad);
            }
            InputControlUtils.TouchResult result = InputControlUtils.upResult(upX, upY, contact, displayId);
            boolean delivered = result == InputControlUtils.TouchResult.DELIVERED;
            boolean swipe = attempt.acceptedMoves > 0;
            if (!delivered) {
                InputControlUtils.TouchDiagnostics diag = InputControlUtils.getDiagnostics();
                recordDriverTouchDiag(
                        "touch_up_failed",
                        displayId,
                        swipe ? "SWIPE_UP" : "TAP_UP",
                        contact,
                        upX,
                        upY,
                        result.name(),
                        diag.lastRejectionReason,
                        diag.backend,
                        InputControlUtils.getConsecutiveDirectFailures()
                );
            }
            Ln.i(TAG + String.format(Locale.US,
                    ": touchUp %s contact=%d at=(%d,%d) held=%dms fps=%.1f minHold=%dms pad=%dms display=%d delivered=%b moves=%d",
                    swipe ? "swipe" : "tap", contact, upX, upY, held, fps, minHold, pad, displayId, delivered, attempt.acceptedMoves));
            boolean ok = delivered && !attempt.failed;
            if (ok && displayId > 0) {
                virtualDisplayDeliveredTouchCount.incrementAndGet();
            }
            return ok;
        } finally {
            if (leaseMgr != null) {
                if (attempt != null && attempt.lease != null) {
                    leaseMgr.release(attempt.lease);
                    attempt.lease = null;
                } else {
                    leaseMgr.releaseAutomationContact(contact);
                }
            }
        }
    }

    public static boolean keyDown(int keyCode, int displayId) {
        if (isBusinessInputBlocked(displayId, "keyDown")) {
            return false;
        }
        Ln.i(TAG + ": keyDown(keyCode=" + keyCode + ", displayId=" + displayId + ")");
        boolean result = InputControlUtils.keyDown(keyCode, displayId);
        Ln.i(TAG + ": keyDown result=" + result);
        return result;
    }

    public static boolean keyUp(int keyCode, int displayId) {
        Ln.i(TAG + ": keyUp(keyCode=" + keyCode + ", displayId=" + displayId + ")");
        boolean result = InputControlUtils.keyUp(keyCode, displayId);
        Ln.i(TAG + ": keyUp result=" + result);
        return result;
    }

    /** 仅保留冒号前的结构化错误码前缀（如 SHELL_FALLBACK_EXIT_1），严禁将原始 stderr/路径/敏感尾段写入 AIDL 环形缓冲。 */
    static String extractDiagErrorCodePrefix(String rawError) {
        if (rawError == null) {
            return null;
        }
        String trimmed = rawError.trim();
        if (trimmed.isEmpty()) {
            return null;
        }
        int colon = trimmed.indexOf(':');
        return colon > 0 ? trimmed.substring(0, colon).trim() : trimmed;
    }

    private static void recordDriverTouchDiag(
            String event,
            int displayId,
            String action,
            int contact,
            int x,
            int y,
            String failureKind,
            String reason,
            String backend,
            int consecutive) {
        boolean sensitive = InputControlUtils.isSensitiveInputActive();
        DisplayInputDiagRing.recordTouchEvent(
                TAG,
                event,
                displayId,
                action,
                sensitive ? DisplayInputDiagRing.NO_CONTACT : contact,
                sensitive ? DisplayInputDiagRing.NO_COORD : x,
                sensitive ? DisplayInputDiagRing.NO_COORD : y,
                failureKind,
                sensitive ? "redacted" : reason,
                backend,
                consecutive
        );
    }
}
