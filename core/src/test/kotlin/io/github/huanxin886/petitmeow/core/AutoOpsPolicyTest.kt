package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.ops.RiskPopupCircuitBreaker
import io.github.huanxin886.petitmeow.core.ops.RiskTripCategory
import io.github.huanxin886.petitmeow.core.ops.ThermalGuardPolicy
import io.github.huanxin886.petitmeow.core.ops.ThermalTier
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AutoOpsPolicyTest {

    @Test
    fun `thermal guard enforces 45C throttle, 50C critical pause, and anti-oscillation cooldown hysteresis`() {
        val guard = ThermalGuardPolicy()

        val normal = guard.evaluate(44.5f)
        assertEquals(ThermalTier.NORMAL, normal.currentTier)
        assertEquals(1, normal.recommendedInferStride)
        assertFalse(normal.shouldPauseImmediately)

        val throttle = guard.evaluate(45.2f)
        assertEquals(ThermalTier.THROTTLE, throttle.currentTier)
        assertTrue(throttle.tierChanged)
        assertEquals(3, throttle.recommendedInferStride)
        assertFalse(throttle.shouldPauseImmediately)

        // Mild dip to 44.0C must hold THROTTLE until <= 43.0C to avoid oscillation,
        // and 49.5C must remain THROTTLE without prematurely tripping critical pause.
        val heldThrottle = guard.evaluate(44.0f)
        assertEquals(ThermalTier.THROTTLE, heldThrottle.currentTier)
        assertFalse(heldThrottle.tierChanged)
        assertEquals(ThermalTier.THROTTLE, guard.evaluate(49.5f).currentTier)

        val critical = guard.evaluate(50.1f)
        assertEquals(ThermalTier.CRITICAL_PAUSE, critical.currentTier)
        assertTrue(critical.shouldPauseImmediately)

        // Must cool down to <= 46.5C / <= 43.0C before leaving CRITICAL_PAUSE / THROTTLE.
        assertEquals(ThermalTier.CRITICAL_PAUSE, guard.evaluate(47.2f).currentTier)
        assertEquals(ThermalTier.THROTTLE, guard.evaluate(46.4f).currentTier)
        assertEquals(ThermalTier.NORMAL, guard.evaluate(42.8f).currentTier)
    }

    @Test
    fun `risk popup circuit breaker trips on explicit @@PETIT RISK@@ and structured login or captcha alerts`() {
        val explicit = RiskPopupCircuitBreaker.evaluateAgentLine(
            "@@PETIT:RISK@@ security_captcha: 检测到安全验证弹窗，立即停止触控",
        )
        assertTrue(explicit.tripped)
        assertEquals(RiskTripCategory.SECURITY_VERIFICATION, explicit.category)

        val remoteLogin = RiskPopupCircuitBreaker.evaluateAgentLine(
            "@@PETIT:ERR@@ 启动守卫：检测到账号在其他设备登录，停止重连",
        )
        assertTrue(remoteLogin.tripped)
        assertEquals(RiskTripCategory.REMOTE_LOGIN_CONFLICT, remoteLogin.category)

        // Normal progress lines must never trip the circuit breaker.
        val routine = RiskPopupCircuitBreaker.evaluateAgentLine(
            "@@PETIT:INFO@@ 海岸短周期步进：上鱼 3 条，绕障 1 次",
        )
        assertFalse(routine.tripped)
    }
}
