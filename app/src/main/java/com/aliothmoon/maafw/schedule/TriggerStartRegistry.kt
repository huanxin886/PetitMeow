package com.aliothmoon.maafw.schedule

/**
 * 定时触发服务的 startId 与在途计数
 *
 * 两个数必须原子地一起更新：上一发的 `finally` 可能在 `onStartCommand` 刚记下 startId、
 * 还没记在途的时候调用 `stopIfIdle()`，`stopSelfResult(latestStartId)` 就会匹配到
 * 还没跑 `scheduleNext` 的这一发，把该规则的闹钟链永久掐断（服务是 START_NOT_STICKY，不重投）。
 *
 * 抽成独立类只为让这条并发协议能被单测覆盖——Service 本身没有 Robolectric 基础设施。
 *
 * 用 `@Synchronized` 而不是两个 `AtomicInteger`：两个独立原子变量之间没有顺序保证，
 * 就算写成「先增在途再写 startId」，读侧仍可能读到「在途为 0 + 新的 startId」的交叉组合。
 * 这里纯内存、纳秒级，直接上锁最直观也最安全。
 */
internal class TriggerStartRegistry {

    private var inFlight = 0
    private var latestStartId = 0

    /** `onStartCommand` 入口：登记 startId 并计入在途，一次完成 */
    @Synchronized
    fun begin(startId: Int) {
        latestStartId = startId
        inFlight++
    }

    /** 一次触发结束（含早退分支），返回剩余在途数 */
    @Synchronized
    fun end(): Int = --inFlight

    @Synchronized
    fun inFlightCount(): Int = inFlight

    /**
     * 可以停服务时返回最近一次的 startId；还有在途触发则返回 null
     *
     * 按 latestStartId 停：其后又有 `startForegroundService` 排进来就停不掉，交给那一发自己收尾。
     */
    @Synchronized
    fun startIdToStop(): Int? = if (inFlight > 0) null else latestStartId
}
