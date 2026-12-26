package com.aliothmoon.maafw.remote.internal

import android.os.Build
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.VirtualDisplayBackendMode
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager.DisplayConfig
import com.aliothmoon.maafw.third.Ln
import io.mockk.clearStaticMockk
import io.mockk.every
import io.mockk.just
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkStatic
import org.junit.After
import org.junit.AfterClass
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.BeforeClass
import org.junit.Test

class BackgroundDisplayTest {

    @Before
    fun setUp() {
        BackgroundDisplay.resetForTest()
        clearStaticMockk(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.e(any()) } just runs
    }

    @After
    fun tearDown() {
        BackgroundDisplay.resetForTest()
    }

    @Test
    fun defaultMode_isAutoAndPrefersLegacyDisplay() {
        val fake = FakeOps(legacyId = 5, legacyTier = 0, legacyGroupId = 2, vdmSupported = true)
        install(fake, sdk = AndroidVersions.API_34_ANDROID_14, mode = BackgroundDisplay.backendMode)

        assertEquals(VirtualDisplayBackendMode.AUTO, BackgroundDisplay.backendMode)
        assertEquals(5, BackgroundDisplay.start())
        val status = BackgroundDisplay.status()
        assertFalse(status.usingVdm)
        assertEquals(5, status.displayId)
        assertEquals(0, status.flagTier)
        assertEquals(2, status.displayGroupId)
        assertTrue(status.hasOwnFocus)
        assertEquals(1, fake.legacyStartCalls)
        assertEquals(0, fake.vdmStartCalls)
    }

    @Test
    fun autoMode_fallsBackToVdmWhenLegacyFailsOnAndroid14Plus() {
        val fake = FakeOps(
            legacyId = DefaultDisplayConfig.DISPLAY_NONE,
            vdmSupported = true,
            vdmId = 17,
            vdmTier = 0,
            vdmGroupId = 4,
        )
        install(fake, sdk = AndroidVersions.API_35_ANDROID_15, mode = VirtualDisplayBackendMode.AUTO)

        assertEquals(17, BackgroundDisplay.start())
        val status = BackgroundDisplay.status()
        assertTrue(status.usingVdm)
        assertEquals(17, status.displayId)
        assertEquals(4, status.displayGroupId)
        assertEquals(1, fake.legacyStartCalls)
        assertEquals(1, fake.legacyStopCalls)
        assertEquals(1, fake.vdmStartCalls)
    }

    @Test
    fun autoMode_belowAndroid14_neverAttemptsVdmFallback() {
        val fake = FakeOps(
            legacyId = DefaultDisplayConfig.DISPLAY_NONE,
            vdmSupported = true,
            vdmId = 17,
        )
        install(fake, sdk = Build.VERSION_CODES.TIRAMISU, mode = VirtualDisplayBackendMode.AUTO)

        assertEquals(DefaultDisplayConfig.DISPLAY_NONE, BackgroundDisplay.start())
        assertEquals(1, fake.legacyStartCalls)
        assertEquals(0, fake.vdmStartCalls)
    }

    @Test
    fun legacy_neverUpgradesToVdmEvenOnGroup0OrDegradedTier() {
        val fake = FakeOps(legacyId = 9, legacyTier = 1, legacyGroupId = 0, vdmSupported = true)
        install(fake, sdk = AndroidVersions.API_35_ANDROID_15, mode = VirtualDisplayBackendMode.LEGACY)

        assertEquals(9, BackgroundDisplay.start())
        assertFalse(BackgroundDisplay.status().usingVdm)
        assertEquals(0, fake.vdmStartCalls)
    }

    @Test
    fun strictVdm_startsIndependentDisplayAndReportsStatus() {
        val fake = FakeOps(vdmSupported = true, vdmId = 14, vdmTier = 0, vdmGroupId = 3)
        install(fake, sdk = AndroidVersions.API_34_ANDROID_14, mode = VirtualDisplayBackendMode.VDM)

        assertEquals(14, BackgroundDisplay.start())
        val status = BackgroundDisplay.status()
        assertTrue(status.usingVdm)
        assertEquals(14, status.displayId)
        assertEquals(0, status.flagTier)
        assertEquals(3, status.displayGroupId)
        assertTrue(status.hasOwnFocus)
        assertEquals(0, fake.legacyStartCalls)
        assertEquals(1, fake.vdmStartCalls)
    }

    @Test
    fun strictVdm_failureOrUnsupportedNeverFallsBackToLegacy() {
        val unavailable = FakeOps(legacyId = 9, vdmSupported = false)
        install(unavailable, sdk = AndroidVersions.API_35_ANDROID_15, mode = VirtualDisplayBackendMode.VDM)
        assertEquals(DefaultDisplayConfig.DISPLAY_NONE, BackgroundDisplay.start())
        assertEquals(0, unavailable.legacyStartCalls)
        assertEquals(0, unavailable.vdmStartCalls)

        val failed = FakeOps(
            legacyId = 9,
            vdmSupported = true,
            vdmError = IllegalStateException("companiondevice service unavailable"),
        )
        install(failed, sdk = AndroidVersions.API_35_ANDROID_15, mode = VirtualDisplayBackendMode.VDM)
        assertEquals(DefaultDisplayConfig.DISPLAY_NONE, BackgroundDisplay.start())
        assertEquals(0, failed.legacyStartCalls)
        assertEquals(1, failed.vdmStartCalls)
    }

    @Test
    fun setBackendMode_belowAndroid14_acceptsAutoAndLegacyAndRejectsVdmOrInvalid() {
        val fake = FakeOps(legacyId = 4)
        install(fake, sdk = Build.VERSION_CODES.TIRAMISU, mode = VirtualDisplayBackendMode.LEGACY)
        assertEquals(4, BackgroundDisplay.start())

        assertTrue(BackgroundDisplay.setBackendMode(VirtualDisplayBackendMode.AUTO))
        assertTrue(BackgroundDisplay.setBackendMode(VirtualDisplayBackendMode.LEGACY))
        assertFalse(BackgroundDisplay.setBackendMode(VirtualDisplayBackendMode.VDM))
        assertFalse(BackgroundDisplay.setBackendMode(-1))
        assertFalse(BackgroundDisplay.setBackendMode(99))
        assertEquals(0, fake.legacyStopCalls)
        assertEquals(4, BackgroundDisplay.displayId())
    }

    @Test
    fun setBackendMode_android14Plus_refusesSwitchWhileDisplayActive() {
        val fake = FakeOps(legacyId = 7, legacyTier = 0, legacyGroupId = 2, vdmSupported = true)
        install(fake, sdk = AndroidVersions.API_34_ANDROID_14, mode = VirtualDisplayBackendMode.LEGACY)
        assertEquals(7, BackgroundDisplay.start())

        assertFalse(BackgroundDisplay.setBackendMode(VirtualDisplayBackendMode.VDM))
        assertEquals(VirtualDisplayBackendMode.LEGACY, BackgroundDisplay.backendMode)
        assertEquals(0, fake.legacyStopCalls)
        assertEquals(7, BackgroundDisplay.displayId())
    }

    @Test
    fun setBackendMode_android14Plus_sameModeKeepsActiveDisplay_andIdleSwitchSucceeds() {
        val fake = FakeOps(legacyId = 7, legacyTier = 0, legacyGroupId = 2, vdmSupported = true)
        install(fake, sdk = AndroidVersions.API_34_ANDROID_14, mode = VirtualDisplayBackendMode.LEGACY)
        assertEquals(7, BackgroundDisplay.start())

        assertTrue(BackgroundDisplay.setBackendMode(VirtualDisplayBackendMode.LEGACY))
        assertEquals(7, BackgroundDisplay.displayId())

        BackgroundDisplay.stop()
        assertTrue(BackgroundDisplay.setBackendMode(VirtualDisplayBackendMode.VDM))
        assertEquals(VirtualDisplayBackendMode.VDM, BackgroundDisplay.backendMode)
    }

    @Test
    fun config_returnsActiveBackendResolution() {
        val fake = FakeOps(
            legacyConfig = DisplayConfig(1280, 720, 240),
            vdmConfig = DisplayConfig(1920, 1080, 280),
            vdmSupported = true,
            vdmId = 11,
        )
        install(fake, sdk = AndroidVersions.API_34_ANDROID_14, mode = VirtualDisplayBackendMode.VDM)
        assertEquals(11, BackgroundDisplay.start())
        assertEquals(DisplayConfig(1920, 1080, 280), BackgroundDisplay.config())
    }

    @Test
    fun lifecycleOperationsExecuteUnderDisplayLifecycleLock() {
        val fake = FakeOps(
            legacyId = 5,
            vdmSupported = true,
            vdmId = 12,
            assertHoldsLifecycleLock = true,
        )
        install(fake, sdk = AndroidVersions.API_34_ANDROID_14, mode = VirtualDisplayBackendMode.LEGACY)

        assertEquals(5, BackgroundDisplay.start())
        BackgroundDisplay.setResolution(1280, 720, 240)
        BackgroundDisplay.stop()
        assertTrue(BackgroundDisplay.setBackendMode(VirtualDisplayBackendMode.VDM))
        assertEquals(12, BackgroundDisplay.start())
        BackgroundDisplay.setResolution(1600, 900, 240)
        BackgroundDisplay.stop()

        assertTrue(fake.allLifecycleOpsHeldLock)
        assertEquals(1, fake.legacyStartCalls)
        assertEquals(1, fake.vdmStartCalls)
        assertTrue(fake.legacyStopCalls >= 2)
        assertTrue(fake.vdmStopCalls >= 2)
    }

    private fun install(fake: FakeOps, sdk: Int, mode: Int) {
        BackgroundDisplay.ops = fake
        BackgroundDisplay.sdkInt = { sdk }
        BackgroundDisplay.backendMode = mode
    }

    private class FakeOps(
        var legacyId: Int = 5,
        var legacyConfig: DisplayConfig = DisplayConfig(),
        var legacyTier: Int = 0,
        var legacyGroupId: Int = 2,
        var legacyOwnFocus: Boolean = true,
        var vdmSupported: Boolean = true,
        var vdmId: Int = 10,
        var vdmConfig: DisplayConfig = DisplayConfig(),
        var vdmTier: Int = 0,
        var vdmGroupId: Int = 3,
        var vdmOwnFocus: Boolean = true,
        var vdmError: Throwable? = null,
        var assertHoldsLifecycleLock: Boolean = false,
    ) : BackgroundDisplay.BackendOps {
        var legacyActive = false
        var vdmActive = false
        var legacyStartCalls = 0
        var legacyStopCalls = 0
        var vdmStartCalls = 0
        var vdmStopCalls = 0
        var allLifecycleOpsHeldLock = true

        private fun recordLockState() {
            if (assertHoldsLifecycleLock && !Thread.holdsLock(DisplayLifecycle.lock)) {
                allLifecycleOpsHeldLock = false
            }
        }

        override fun startLegacy(): Int {
            recordLockState()
            legacyStartCalls++
            legacyActive = legacyId != DefaultDisplayConfig.DISPLAY_NONE
            return legacyId
        }

        override fun stopLegacy() {
            recordLockState()
            legacyStopCalls++
            legacyActive = false
        }

        override fun setLegacyResolution(width: Int, height: Int, dpi: Int) {
            recordLockState()
            legacyConfig = DisplayConfig(width, height, dpi)
        }

        override fun legacyDisplayId(): Int = if (legacyActive) legacyId else DefaultDisplayConfig.DISPLAY_NONE
        override fun legacyConfig(): DisplayConfig = legacyConfig
        override fun legacyFlagTier(): Int = if (legacyActive) legacyTier else VirtualDisplayManager.FLAG_TIER_NONE
        override fun legacyDisplayGroupId(): Int =
            if (legacyActive) legacyGroupId else VirtualDisplayManager.DISPLAY_GROUP_UNKNOWN
        override fun legacyHasOwnFocus(): Boolean = legacyActive && legacyOwnFocus

        override fun isVdmSupported(): Boolean = vdmSupported

        override fun startVdm(): Int {
            recordLockState()
            vdmStartCalls++
            vdmError?.let { throw it }
            vdmActive = vdmId != DefaultDisplayConfig.DISPLAY_NONE
            return vdmId
        }

        override fun stopVdm() {
            recordLockState()
            vdmStopCalls++
            vdmActive = false
        }

        override fun setVdmResolution(width: Int, height: Int, dpi: Int) {
            recordLockState()
            vdmConfig = DisplayConfig(width, height, dpi)
        }

        override fun vdmDisplayId(): Int = if (vdmActive) vdmId else DefaultDisplayConfig.DISPLAY_NONE
        override fun vdmConfig(): DisplayConfig = vdmConfig
        override fun vdmFlagTier(): Int = if (vdmActive) vdmTier else VirtualDisplayManager.FLAG_TIER_NONE
        override fun vdmDisplayGroupId(): Int =
            if (vdmActive) vdmGroupId else VirtualDisplayManager.DISPLAY_GROUP_UNKNOWN
        override fun vdmHasOwnFocus(): Boolean = vdmActive && vdmOwnFocus
    }

    companion object {
        @JvmStatic
        @BeforeClass
        fun mockStatics() = mockkStatic(Ln::class)

        @JvmStatic
        @AfterClass
        fun unmockStatics() = unmockkStatic(Ln::class)
    }
}
