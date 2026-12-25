package com.aliothmoon.maafw.remote.internal

import com.aliothmoon.maafw.constant.WakeUnlockResult
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.PowerManager
import com.aliothmoon.maafw.third.wrappers.WindowManager
import io.mockk.every
import io.mockk.just
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import io.mockk.verify
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

class WakeUnlockControllerPowerTest {

    private val defaultPoweredOff = WakeUnlockController.isHardwarePanelPoweredOff
    private val defaultRestorePower = WakeUnlockController.restoreHardwarePanelPower

    @Before
    fun setUp() {
        mockkStatic(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.e(any()) } just runs
        every { Ln.e(any(), any()) } just runs
    }

    @After
    fun tearDown() {
        WakeUnlockController.isHardwarePanelPoweredOff = defaultPoweredOff
        WakeUnlockController.restoreHardwarePanelPower = defaultRestorePower
        unmockkStatic(Ln::class)
    }

    @Test
    fun ensureScreenOn_restoresHardwarePanelEvenWhenPowerManagerReportsScreenOn() {
        val pm = mockk<PowerManager>()
        every { pm.isScreenOn(0) } returns true

        var poweredOff = true
        var restoreCalls = 0
        WakeUnlockController.isHardwarePanelPoweredOff = { poweredOff }
        WakeUnlockController.restoreHardwarePanelPower = {
            restoreCalls++
            poweredOff = false
            true
        }

        assertTrue(WakeUnlockController.ensureScreenOn(pm))
        assertEquals(1, restoreCalls)
        assertFalse(poweredOff)
        verify(exactly = 0) { pm.wakeUp() }
    }

    @Test
    fun ensureScreenOn_returnsFalseWhenPanelRestoreFailsWhileSystemReportsAwake() {
        val pm = mockk<PowerManager>()
        every { pm.isScreenOn(0) } returns true

        var restoreCalls = 0
        WakeUnlockController.isHardwarePanelPoweredOff = { true }
        WakeUnlockController.restoreHardwarePanelPower = {
            restoreCalls++
            false
        }

        assertFalse(WakeUnlockController.ensureScreenOn(pm))
        assertEquals(1, restoreCalls)
    }

    @Test
    fun ensureScreenOn_skipsHardwareRestoreWhenPanelWasNotPoweredOff() {
        val pm = mockk<PowerManager>()
        every { pm.isScreenOn(0) } returns true

        var restoreCalls = 0
        WakeUnlockController.isHardwarePanelPoweredOff = { false }
        WakeUnlockController.restoreHardwarePanelPower = {
            restoreCalls++
            true
        }

        assertTrue(WakeUnlockController.ensureScreenOn(pm))
        assertEquals(0, restoreCalls)
    }

    @Test
    fun v19_nonAsciiUnicodeDigitsAreRejectedForPinUnlockAndCredentialEncryption() {
        // V19: 阿拉伯文数字 '٠١٢٣' 与全角数字 '１２３４' 在 Char.isDigit() 下为 true，必须被 ASCII '0'..'9' 过滤/拒绝
        assertEquals("", AppSettingsManager.encryptWakeCredential("٠١٢٣１２３４"))

        val pm = mockk<PowerManager>()
        val wm = mockk<WindowManager>()
        every { pm.isScreenOn(0) } returns true
        every { wm.isKeyguardLocked } returns true
        every { wm.isKeyguardSecure(0) } returns true
        every { wm.dismissKeyguard() } returns true
        WakeUnlockController.isHardwarePanelPoweredOff = { false }

        assertEquals(WakeUnlockResult.CREDENTIAL_REQUIRED, WakeUnlockController.doUnlockGuarded("١٢٣٤", pm, wm))
        assertEquals(WakeUnlockResult.CREDENTIAL_REQUIRED, WakeUnlockController.doUnlockGuarded("１２３４", pm, wm))
    }
}
