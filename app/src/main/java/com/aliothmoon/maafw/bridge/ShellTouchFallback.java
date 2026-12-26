package com.aliothmoon.maafw.bridge;

import com.aliothmoon.maafw.third.Ln;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

/**
 * 虚拟屏直注入连续被 InputDispatcher 丢弃或因 INJECT_EVENTS 拒绝时的受控兜底执行器。
 *
 * <p>设计约束：
 * <ul>
 *   <li>仅允许作用于虚拟屏（{@code displayId > 0}），绝不触碰物理主屏 {@code Display #0}；</li>
 *   <li>直接通过 argv 数组拉起 {@code input -d <displayId> tap/swipe ...}，禁止 {@code sh -c} 拼接，杜绝命令注入；</li>
 *   <li>单次执行强制 3 秒超时与错误输出截断，仅在直注入失败时介入，不影响正常设备真多指零延迟路径。</li>
 * </ul>
 */
public final class ShellTouchFallback {

    private static final String TAG = "ShellTouchFallback";

    /** 连续直注入失败达到该阈值即启用 shell 兜底（自动化路径避免单次偶发 DROPPED 误切换，同时在持续拦截的云手机快速自愈） */
    public static final int CONSECUTIVE_DROP_FALLBACK_THRESHOLD = 3;
    /** 预览手操单指独立连续丢弃阈值：需跨 4 次独立按下持续非 SecurityException DROPPED 才做单次非粘性降级 */
    public static final int PREVIEW_CONSECUTIVE_DROP_FALLBACK_THRESHOLD = 4;
    /** 仅当按住时长 >= 220ms 才转成原地 swipe 长按，避免 55~190ms 常规点击在兜底时误触发快捷食物槽长按菜单 */
    public static final long LONG_PRESS_THRESHOLD_MS = 220L;
    public static final long MIN_SWIPE_DURATION_MS = 80L;
    public static final long MAX_HOLD_SWIPE_DURATION_MS = 2_000L;
    public static final long MAX_SWIPE_DURATION_MS = 10_000L;
    public static final long DEFAULT_EXEC_TIMEOUT_MS = 3_000L;
    private static final int MAX_OUTPUT_SNIPPET_BYTES = 256;

    public static final class ExecResult {
        public final boolean succeeded;
        public final boolean timedOut;
        public final int exitCode;
        public final String outputSnippet;

        public ExecResult(boolean succeeded, boolean timedOut, int exitCode, String outputSnippet) {
            this.succeeded = succeeded;
            this.timedOut = timedOut;
            this.exitCode = exitCode;
            this.outputSnippet = outputSnippet;
        }
    }

    public interface CommandExecutor {
        ExecResult execute(List<String> argv, long timeoutMs);
    }

    private static final long REAP_TIMEOUT_MS = 200L;

    private static final CommandExecutor DEFAULT_EXECUTOR = new CommandExecutor() {
        @Override
        public ExecResult execute(List<String> argv, long timeoutMs) {
            Process process = null;
            try {
                process = new ProcessBuilder(argv)
                        .redirectErrorStream(true)
                        .start();
                boolean finished = process.waitFor(timeoutMs, TimeUnit.MILLISECONDS);
                if (!finished) {
                    destroyAndReap(process);
                    return new ExecResult(false, true, -1, "timeout");
                }
                int exitCode = process.exitValue();
                String snippet = readBoundedOutput(process.getInputStream());
                return new ExecResult(exitCode == 0, false, exitCode, snippet);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                destroyAndReap(process);
                return new ExecResult(false, false, -1, "interrupted");
            } catch (IOException | RuntimeException e) {
                destroyAndReap(process);
                String msg = e.getMessage();
                String snippet = (msg == null || msg.isEmpty())
                        ? e.getClass().getSimpleName()
                        : e.getClass().getSimpleName() + ": " + msg;
                return new ExecResult(false, false, -1, truncateSnippet(snippet));
            } finally {
                closeProcessStreams(process);
            }
        }
    };

    private static void destroyAndReap(Process process) {
        if (process == null) {
            return;
        }
        try {
            process.destroyForcibly();
            process.waitFor(REAP_TIMEOUT_MS, TimeUnit.MILLISECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } catch (RuntimeException ignored) {
            // 收割兜底绝不再抛异常
        }
    }

    private static void closeProcessStreams(Process process) {
        if (process == null) {
            return;
        }
        closeQuietly(process.getInputStream());
        closeQuietly(process.getOutputStream());
        closeQuietly(process.getErrorStream());
    }

    private static void closeQuietly(java.io.Closeable closeable) {
        if (closeable == null) {
            return;
        }
        try {
            closeable.close();
        } catch (IOException | RuntimeException ignored) {
            // 忽略已关闭或断管流异常
        }
    }

    private static volatile CommandExecutor executor = DEFAULT_EXECUTOR;
    private static final AtomicInteger stickyDisplayId = new AtomicInteger(-1);
    private static final AtomicLong attemptCount = new AtomicLong(0L);
    private static final AtomicLong successCount = new AtomicLong(0L);
    private static final AtomicLong failureCount = new AtomicLong(0L);
    /** 当轮独立统计（每次新 run 启动前通过 resetRunCounters 清零，与进程级累计严格区分）。 */
    private static final AtomicLong runAttemptCount = new AtomicLong(0L);
    private static final AtomicLong runSuccessCount = new AtomicLong(0L);
    private static final AtomicReference<String> lastOutcome = new AtomicReference<>("none");
    private static final AtomicReference<String> lastError = new AtomicReference<>(null);

    private ShellTouchFallback() {
    }

    public static void setExecutorForTest(CommandExecutor testExecutor) {
        executor = testExecutor != null ? testExecutor : DEFAULT_EXECUTOR;
    }

    public static void resetForTest() {
        executor = DEFAULT_EXECUTOR;
        clearStickyDisplay();
        attemptCount.set(0L);
        successCount.set(0L);
        failureCount.set(0L);
        runAttemptCount.set(0L);
        runSuccessCount.set(0L);
        lastOutcome.set("none");
        lastError.set(null);
    }

    /** 新一轮任务启动时仅清空当轮计数，保留进程级累计计数兼容既有诊断字段。 */
    public static void resetRunCounters() {
        runAttemptCount.set(0L);
        runSuccessCount.set(0L);
    }

    public static void clearStickyDisplay() {
        stickyDisplayId.set(-1);
    }

    /** 直注入在该虚拟屏重新确认 DELIVERED 时自愈解除旧粘性锁定。 */
    public static void clearStickyDisplayIfMatches(int displayId) {
        if (displayId > 0) {
            stickyDisplayId.compareAndSet(displayId, -1);
        }
    }

    public static boolean hasStickyDisplay() {
        return stickyDisplayId.get() > 0;
    }

    public static boolean isStickyForDisplay(int displayId) {
        return displayId > 0 && stickyDisplayId.get() == displayId;
    }

    /**
     * 判定直注入失败后是否触发虚拟屏 shell 兜底：
     * - 仅允许 {@code displayId > 0}；
     * - 遇到 SecurityException("INJECT_EVENTS") 立即触发（且允许锁定粘性）；
     * - 普通 DROPPED 仅在连续达到阈值时触发单次非粘性兜底，或已因权限拒绝锁定粘性时复用。
     */
    public static boolean shouldFallbackOnDirectFailure(
            int displayId,
            boolean securityException,
            int consecutiveDirectFailures) {
        return shouldFallbackOnDirectFailure(
                displayId,
                securityException,
                consecutiveDirectFailures,
                CONSECUTIVE_DROP_FALLBACK_THRESHOLD
        );
    }

    /**
     * 支持自定义连续丢弃阈值的兜底判定重载（预览手操传入 {@link #PREVIEW_CONSECUTIVE_DROP_FALLBACK_THRESHOLD}）。
     */
    public static boolean shouldFallbackOnDirectFailure(
            int displayId,
            boolean securityException,
            int consecutiveDirectFailures,
            int dropThreshold) {
        if (displayId <= 0) {
            return false;
        }
        int effectiveThreshold = Math.max(1, dropThreshold);
        return securityException
                || consecutiveDirectFailures >= effectiveThreshold
                || isStickyForDisplay(displayId);
    }

    public static int clampCoord(int value, int maxExclusive) {
        if (maxExclusive > 0) {
            return Math.max(0, Math.min(value, maxExclusive - 1));
        }
        return Math.max(0, value);
    }

    public static List<String> buildTapArgs(int displayId, int x, int y, long holdMs, int maxWidth, int maxHeight) {
        int cx = clampCoord(x, maxWidth);
        int cy = clampCoord(y, maxHeight);
        if (holdMs >= LONG_PRESS_THRESHOLD_MS) {
            long clampedHold = Math.min(Math.max(holdMs, MIN_SWIPE_DURATION_MS), MAX_HOLD_SWIPE_DURATION_MS);
            return Arrays.asList(
                    "input", "-d", String.valueOf(displayId),
                    "swipe",
                    String.valueOf(cx), String.valueOf(cy),
                    String.valueOf(cx), String.valueOf(cy),
                    String.valueOf(clampedHold)
            );
        }
        return Arrays.asList(
                "input", "-d", String.valueOf(displayId),
                "tap",
                String.valueOf(cx), String.valueOf(cy)
        );
    }

    public static List<String> buildSwipeArgs(
            int displayId,
            int x1,
            int y1,
            int x2,
            int y2,
            long durationMs,
            int maxWidth,
            int maxHeight) {
        int sx = clampCoord(x1, maxWidth);
        int sy = clampCoord(y1, maxHeight);
        int ex = clampCoord(x2, maxWidth);
        int ey = clampCoord(y2, maxHeight);
        long clampedDuration = Math.min(Math.max(durationMs, MIN_SWIPE_DURATION_MS), MAX_SWIPE_DURATION_MS);
        return Arrays.asList(
                "input", "-d", String.valueOf(displayId),
                "swipe",
                String.valueOf(sx), String.valueOf(sy),
                String.valueOf(ex), String.valueOf(ey),
                String.valueOf(clampedDuration)
        );
    }

    public static boolean dispatchTap(int displayId, int x, int y, long holdMs, int maxWidth, int maxHeight) {
        return dispatchTap(displayId, x, y, holdMs, maxWidth, maxHeight, false);
    }

    public static boolean dispatchTap(
            int displayId,
            int x,
            int y,
            long holdMs,
            int maxWidth,
            int maxHeight,
            boolean allowSticky) {
        if (displayId <= 0) {
            return false;
        }
        return runCommand(displayId, buildTapArgs(displayId, x, y, holdMs, maxWidth, maxHeight), allowSticky);
    }

    public static boolean dispatchSwipe(
            int displayId,
            int x1,
            int y1,
            int x2,
            int y2,
            long durationMs,
            int maxWidth,
            int maxHeight) {
        return dispatchSwipe(displayId, x1, y1, x2, y2, durationMs, maxWidth, maxHeight, false);
    }

    public static boolean dispatchSwipe(
            int displayId,
            int x1,
            int y1,
            int x2,
            int y2,
            long durationMs,
            int maxWidth,
            int maxHeight,
            boolean allowSticky) {
        if (displayId <= 0) {
            return false;
        }
        return runCommand(displayId, buildSwipeArgs(displayId, x1, y1, x2, y2, durationMs, maxWidth, maxHeight), allowSticky);
    }

    public static boolean dispatchGesture(
            int displayId,
            int startX,
            int startY,
            int endX,
            int endY,
            long durationMs,
            int maxWidth,
            int maxHeight) {
        return dispatchGesture(displayId, startX, startY, endX, endY, durationMs, maxWidth, maxHeight, false);
    }

    public static boolean dispatchGesture(
            int displayId,
            int startX,
            int startY,
            int endX,
            int endY,
            long durationMs,
            int maxWidth,
            int maxHeight,
            boolean allowSticky) {
        if (displayId <= 0) {
            return false;
        }
        int sx = clampCoord(startX, maxWidth);
        int sy = clampCoord(startY, maxHeight);
        int ex = clampCoord(endX, maxWidth);
        int ey = clampCoord(endY, maxHeight);
        if (sx == ex && sy == ey) {
            return dispatchTap(displayId, sx, sy, durationMs, maxWidth, maxHeight, allowSticky);
        }
        return dispatchSwipe(displayId, sx, sy, ex, ey, durationMs, maxWidth, maxHeight, allowSticky);
    }

    private static boolean runCommand(int displayId, List<String> argv, boolean allowSticky) {
        attemptCount.incrementAndGet();
        runAttemptCount.incrementAndGet();
        ExecResult res = executor.execute(argv, DEFAULT_EXEC_TIMEOUT_MS);
        if (res != null && res.succeeded) {
            successCount.incrementAndGet();
            runSuccessCount.incrementAndGet();
            lastOutcome.set("ok");
            lastError.set(null);
            // 仅确定性 INJECT_EVENTS 权限拒绝允许锁定粘性兜底；普通 DROPPED 绝不焊死虚拟屏模式
            if (allowSticky) {
                stickyDisplayId.set(displayId);
            }
            InputControlUtils.recordShellFallbackOutcome(true, null);
            return true;
        }
        failureCount.incrementAndGet();
        String outcome;
        String detail;
        if (res == null) {
            outcome = "error";
            detail = "SHELL_FALLBACK_NULL_RESULT";
        } else if (res.timedOut) {
            outcome = "timeout";
            detail = "SHELL_FALLBACK_TIMEOUT";
        } else {
            outcome = "exit_" + res.exitCode;
            String snippet = res.outputSnippet == null ? "" : res.outputSnippet.trim();
            if (snippet.contains("INJECT_EVENTS")) {
                detail = "SHELL_FALLBACK_INJECT_EVENTS_DENIED";
            } else if (!snippet.isEmpty()) {
                detail = String.format(Locale.US, "SHELL_FALLBACK_EXIT_%d:%s", res.exitCode, snippet);
            } else {
                detail = String.format(Locale.US, "SHELL_FALLBACK_EXIT_%d", res.exitCode);
            }
        }
        lastOutcome.set(outcome);
        lastError.set(detail);
        InputControlUtils.recordShellFallbackOutcome(false, detail);
        Ln.w(TAG + ": shell touch fallback failed displayId=" + displayId
                + " outcome=" + outcome + " detail=" + detail);
        return false;
    }

    public static long getAttemptCount() {
        return attemptCount.get();
    }

    public static long getSuccessCount() {
        return successCount.get();
    }

    public static long getRunAttemptCount() {
        return runAttemptCount.get();
    }

    public static long getRunSuccessCount() {
        return runSuccessCount.get();
    }

    public static long getFailureCount() {
        return failureCount.get();
    }

    public static String getLastOutcome() {
        return lastOutcome.get();
    }

    public static String getLastError() {
        return lastError.get();
    }

    private static String readBoundedOutput(InputStream stream) {
        if (stream == null) {
            return "";
        }
        try (InputStream in = stream) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[128];
            int total = 0;
            int read;
            while (total < MAX_OUTPUT_SNIPPET_BYTES && (read = in.read(buf)) != -1) {
                int toWrite = Math.min(read, MAX_OUTPUT_SNIPPET_BYTES - total);
                out.write(buf, 0, toWrite);
                total += toWrite;
            }
            return truncateSnippet(out.toString(StandardCharsets.UTF_8.name()));
        } catch (IOException ignored) {
            return "";
        }
    }

    private static String truncateSnippet(String raw) {
        if (raw == null) {
            return "";
        }
        String singleLine = raw.replace('\r', ' ').replace('\n', ' ').trim();
        if (singleLine.length() <= MAX_OUTPUT_SNIPPET_BYTES) {
            return singleLine;
        }
        return singleLine.substring(0, MAX_OUTPUT_SNIPPET_BYTES);
    }
}
