package com.aliothmoon.maafw.schedule

import java.util.concurrent.atomic.AtomicInteger

/**
 * 定时触发服务的 startId 与在途计数
 *
 * 两个数必须原子地一起更新：上一发的 `finally` 可能在 `onStartCommand` 刚记下 startId、
 * 还没记在途的时候调用 `stopIfIdle()`，`stopSelfResult(latestStartId)` 就会匹配到
 * 还没跑 `scheduleNext` 的这一发，把该规则的闹钟链永久掐断（服务是 START_NOT_STICKY，不重投）。
 *
 * 抽成独立类只为让这条并发协议能被单测覆盖——Service 本身没有 Robolectric 基础设施。
 */
internal class TriggerStartRegistry {

    private val inFlight = AtomicInteger(0)
    private val latestStartId = AtomicInteger(0)

    /** `onStartCommand` 入口：登记 startId 并计入在途，一次完成 */
    fun begin(startId: Int) {
        latestStartId.set(startId)
        inFlight.incrementAndGet()
    }

    /** 一次触发结束（含早退分支），返回剩余在途数 */
    fun end(): Int = inFlight.decrementAndGet()

    fun inFlightCount(): Int = inFlight.get()

    /**
     * 可以停服务时返回最近一次的 startId；还有在途触发则返回 null
     *
     * 按 latestStartId 停：其后又有 `startForegroundService` 排进来就停不掉，交给那一发自己收尾。
     */
    fun startIdToStop(): Int? = if (inFlight.get() > 0) null else latestStartId.get()
}
