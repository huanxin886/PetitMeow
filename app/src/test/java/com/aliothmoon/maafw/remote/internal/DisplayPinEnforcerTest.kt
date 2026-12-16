package com.aliothmoon.maafw.remote.internal

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DisplayPinEnforcerTest {

    @Test
    fun `DisplayPinBudget enforces cooldown and sliding window cap without looping`() {
        val budget = DisplayPinBudget(
            minCooldownMs = 800L,
            windowMs = 10_000L,
            maxAttemptsPerWindow = 3,
        )

        assertTrue(budget.tryAcquire(1_000L))
        // 冷却期内拒绝
        assertFalse(budget.tryAcquire(1_500L))
        assertTrue(budget.tryAcquire(1_900L))
        assertTrue(budget.tryAcquire(3_000L))
        // 窗口内达到上限 3 次，继续请求被限流
        assertFalse(budget.tryAcquire(5_000L))
        // 超过 10s 滑窗后首条记录过期，恢复放行
        assertTrue(budget.tryAcquire(11_100L))
        budget.reset()
        assertTrue(budget.tryAcquire(11_200L))
    }
}
