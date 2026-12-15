package com.aliothmoon.maafw.bridge;


import android.content.pm.PackageInfo;
import android.os.SystemClock;

import com.aliothmoon.maafw.remote.internal.ActivityUtils;
import com.aliothmoon.maafw.remote.internal.FrameHealthVerdict;
import com.aliothmoon.maafw.remote.internal.GameFpsMonitor;
import com.aliothmoon.maafw.remote.internal.PrimaryDisplayManager;
import com.aliothmoon.maafw.remote.internal.StaleFrameGuard;
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager;
import com.aliothmoon.maafw.third.FakeContext;
import com.aliothmoon.maafw.third.Ln;

import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.concurrent.ConcurrentHashMap;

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

    /** Per-contact gesture attempt ledger so dropped DOWN never masquerades as a delivered swipe. */
    private static final class TouchAttempt {
        boolean acceptedDown;
        boolean failed;
        long downUptimeMs;
        int acceptedMoves;
    }

    private static final ConcurrentHashMap<Integer, TouchAttempt> attempts = new ConcurrentHashMap<>();

    static void resetForTest() {
        attempts.clear();
        InputControlUtils.resetForTest();
    }

    private DriverClass() {
    }

    public static boolean startApp(String packageName, int displayId, boolean forceStop) {
        Ln.i(TAG + String.format(Locale.US, "%s %d %b", packageName, displayId, forceStop));
        logTargetAppInfo(packageName, displayId, forceStop);
        targetPackage = ActivityUtils.packageNameOf(packageName);
        if (displayId == PrimaryDisplayManager.DISPLAY_ID) {
            return ActivityUtils.startAppOnPrimaryDisplay(
                    packageName,
                    forceStop,
                    VirtualDisplayManager.INSTANCE.getDisplayId()
            );
        }
        String target = ActivityUtils.packageNameOf(packageName);
        boolean ret = ActivityUtils.startApp(packageName, displayId, forceStop, true);
        if (ret) {
            // 部分 ROM（如 One UI）会把游戏从虚拟屏挪回主屏，启动后校验并尝试拉回；
            // 拉不回则快速失败，避免识别对着虚拟屏空转
            // 这里比对的是包名，PI 给的可能是 "包名/Activity"，先拆
            ret = ActivityUtils.ensureAppOnDisplay(target, displayId);
            if (!ret) {
                Ln.e(TAG + ": " + target + " could not be pinned on display " + displayId);
            } else {
                // 到这里任务一定在屏上了；startApp 里那次在冷启动时常常还找不到任务
                ActivityUtils.excludeFromRecents(target, displayId);
            }
        }
        if (ret) {
            awaitFirstFrame();
            GameFpsMonitor.start(target);
        }
        return ret;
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

    private static void awaitFirstFrame() {
        long baseline = NativeBridgeLib.getFrameCount();
        int elapsed = 0;
        while (NativeBridgeLib.getFrameCount() <= baseline && elapsed < FRAME_WAIT_TIMEOUT_MS) {
            try {
                Thread.sleep(FRAME_WAIT_INTERVAL_MS);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                break;
            }
            elapsed += FRAME_WAIT_INTERVAL_MS;
        }
        if (elapsed >= FRAME_WAIT_TIMEOUT_MS) {
            Ln.w(TAG + ": awaitFirstFrame timed out after " + FRAME_WAIT_TIMEOUT_MS + "ms");
        }
    }

    /* 热路径：一次 Swipe / MultiSwipe 会连发几十次。坐标由框架记，这里不打日志 */

    /**
     * Retry a single transient DROPPED DOWN after 40ms; if still DROPPED or FAILED, mark the attempt failed
     * and return false so callers never mistake an undelivered gesture for success.
     */
    public static boolean touchDown(int x, int y, int contact, int displayId) {
        TouchAttempt attempt = new TouchAttempt();
        attempts.put(contact, attempt);
        if (isBusinessInputBlocked(displayId, "touchDown")) {
            attempt.acceptedDown = false;
            attempt.failed = true;
            return false;
        }
        InputControlUtils.TouchResult result = InputControlUtils.down(x, y, contact, displayId);
        if (result == InputControlUtils.TouchResult.DROPPED) {
            SystemClock.sleep(40);
            result = InputControlUtils.down(x, y, contact, displayId);
        }
        if (result == InputControlUtils.TouchResult.DELIVERED && InputControlUtils.hasActiveSlot(contact)) {
            attempt.acceptedDown = true;
            attempt.downUptimeMs = SystemClock.uptimeMillis();
            return true;
        }
        attempt.acceptedDown = false;
        attempt.failed = true;
        Ln.w(TAG + String.format(Locale.US,
                ": touchDown not delivered contact=%d at=(%d,%d) result=%s display=%d",
                contact, x, y, result.name(), displayId));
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
            return hover == InputControlUtils.TouchResult.DELIVERED || hover == InputControlUtils.TouchResult.NOOP;
        }
        if (attempt.failed || !attempt.acceptedDown || !InputControlUtils.hasActiveSlot(contact)) {
            attempt.failed = true;
            return false;
        }
        InputControlUtils.TouchResult result = InputControlUtils.moveResult(x, y, contact, displayId);
        if (result == InputControlUtils.TouchResult.DELIVERED) {
            attempt.acceptedMoves++;
            return true;
        }
        attempt.failed = true;
        return false;
    }

    /**
     * Pad hold duration before lift and emit the touchUp log strictly after InputControlUtils.upResult returns.
     */
    public static boolean touchUp(int x, int y, int contact, int displayId) {
        TouchAttempt attempt = attempts.remove(contact);
        if (attempt == null) {
            // Preserve bare UP compatibility when no prior touchDown attempt exists.
            InputControlUtils.TouchResult bare = InputControlUtils.upResult(x, y, contact, displayId);
            return bare == InputControlUtils.TouchResult.DELIVERED || bare == InputControlUtils.TouchResult.NOOP;
        }
        if (!attempt.acceptedDown) {
            return false;
        }
        long held = SystemClock.uptimeMillis() - attempt.downUptimeMs;
        float fps = GameFpsMonitor.currentFps();
        long minHold = TapHoldPolicy.minHoldMs(fps);
        long pad = TapHoldPolicy.padMs(held, fps);
        if (pad > 0) {
            SystemClock.sleep(pad);
        }
        InputControlUtils.TouchResult result = InputControlUtils.upResult(x, y, contact, displayId);
        boolean delivered = result == InputControlUtils.TouchResult.DELIVERED;
        boolean swipe = attempt.acceptedMoves > 0;
        Ln.i(TAG + String.format(Locale.US,
                ": touchUp %s contact=%d at=(%d,%d) held=%dms fps=%.1f minHold=%dms pad=%dms display=%d delivered=%b moves=%d",
                swipe ? "swipe" : "tap", contact, x, y, held, fps, minHold, pad, displayId, delivered, attempt.acceptedMoves));
        return delivered && !attempt.failed;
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
}
