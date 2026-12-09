package com.aliothmoon.maafw.schedule

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

/**
 * `ScheduleExecutionService` 的 startId / 在途计数协议
 *
 * 回归的是 v0.3.2 的一个真 P0：`onStartCommand` 先记 startId、后记在途，
 * 上一发的 `finally` 落在这两步之间时会把还没跑 `scheduleNext` 的这一发停掉，
 * 该规则的闹钟链从此永久中断。
 */
class TriggerStartRegistryTest {

    @Test
    fun `a running trigger cannot be stopped by the previous round finishing`() {
        val registry = TriggerStartRegistry()
        registry.begin(1)
        assertNull("第一发还没收尾就停服务，会掐掉它的 scheduleNext", registry.startIdToStop())
        registry.end()

        assertEquals(1, registry.startIdToStop())

        // 上一发的 finally 与新的 onStartCommand 撞车：新一发已 begin 就不能停
        registry.begin(2)
        assertNull(registry.startIdToStop())
        registry.end()
        assertEquals(2, registry.startIdToStop())
    }

    @Test
    fun `concurrent triggers balance and only the last startId is stopped`() {
        val registry = TriggerStartRegistry()
        repeat(50) { registry.begin(it + 1) }

        repeat(49) { registry.end() }
        assertNull("还有一个在途，不能停", registry.startIdToStop())

        registry.end()
        assertEquals(50, registry.startIdToStop())
    }

    @Test
    fun `early return pairs begin with end`() {
        val registry = TriggerStartRegistry()
        registry.begin(7)
        // 早退分支（按钮 / 非法 intent / startForeground 抛异常）走 finally 配对
        assertEquals(0, registry.end())
        assertEquals(7, registry.startIdToStop())
    }
}
