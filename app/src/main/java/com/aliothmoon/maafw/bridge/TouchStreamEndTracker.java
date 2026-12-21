package com.aliothmoon.maafw.bridge;

import java.util.HashMap;
import java.util.Map;

/**
 * 按 displayId 独立追踪整条全指手势流结束（ACTION_UP / ACTION_CANCEL / shell 兜底完成）的 uptime，
 * 避免主屏与虚拟屏交替结束手势时互相覆写，供 DriverClass 在开启新流前零叠加补齐跨帧间隔。
 */
final class TouchStreamEndTracker {

    private final Map<Integer, Long> lastEndByDisplay = new HashMap<>();

    void recordEnded(int displayId, long uptimeMs) {
        lastEndByDisplay.put(displayId, uptimeMs);
    }

    long elapsedMs(int displayId, long nowUptimeMs) {
        Long last = lastEndByDisplay.get(displayId);
        if (last == null) {
            return -1L;
        }
        return Math.max(0L, nowUptimeMs - last);
    }

    void clear() {
        lastEndByDisplay.clear();
    }
}
