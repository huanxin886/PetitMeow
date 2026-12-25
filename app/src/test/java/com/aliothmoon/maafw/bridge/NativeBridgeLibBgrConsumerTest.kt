package com.aliothmoon.maafw.bridge

import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class NativeBridgeLibBgrConsumerTest {

    @After
    fun tearDown() {
        NativeBridgeLib.setBgrConsumerBridgeForTest(null)
    }

    @Test
    fun `default bridge starts false aligned with native and falls back to active true when native library is not loaded`() {
        NativeBridgeLib.setBgrConsumerBridgeForTest(null)
        assertFalse(NativeBridgeLib.isBgrConsumerActive())

        // JVM 单测环境下 libbridge.so 未加载，不应抛 UnsatisfiedLinkError 且触发安全回退为 true
        NativeBridgeLib.setBgrConsumerActive(false)
        assertTrue(NativeBridgeLib.isBgrConsumerActive())
    }

    @Test
    fun `toggling forwards state to native bridge and tracks effective flag`() {
        val recorded = mutableListOf<Boolean>()
        NativeBridgeLib.setBgrConsumerBridgeForTest { active -> recorded += active }

        NativeBridgeLib.setBgrConsumerActive(false)
        assertFalse(NativeBridgeLib.isBgrConsumerActive())

        NativeBridgeLib.setBgrConsumerActive(true)
        assertTrue(NativeBridgeLib.isBgrConsumerActive())

        assertEquals(listOf(false, true), recorded)
    }

    @Test
    fun `missing symbol catches UnsatisfiedLinkError falls back to true and short-circuits retries`() {
        var calls = 0
        NativeBridgeLib.setBgrConsumerBridgeForTest {
            calls++
            throw UnsatisfiedLinkError("nativeSetBgrConsumerActive missing in older libbridge.so")
        }

        NativeBridgeLib.setBgrConsumerActive(false)
        assertTrue(NativeBridgeLib.isBgrConsumerActive())
        assertEquals(1, calls)

        // 标记不可用后应直接短路维持 true，不再反复触发 UnsatisfiedLinkError
        NativeBridgeLib.setBgrConsumerActive(false)
        NativeBridgeLib.setBgrConsumerActive(true)
        assertTrue(NativeBridgeLib.isBgrConsumerActive())
        assertEquals(1, calls)
    }
}
