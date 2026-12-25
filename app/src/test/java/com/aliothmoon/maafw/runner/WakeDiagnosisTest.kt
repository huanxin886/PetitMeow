package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.UnlockCredential
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.schedule.WakeResult
import java.time.ZoneOffset
import org.junit.Assert.assertEquals
import org.junit.Test

class WakeDiagnosisTest {

    private val yes = uiTextOf(R.string.run_log_wake_yes)
    private val no = uiTextOf(R.string.run_log_wake_no)
    private val unknown = uiTextOf(R.string.run_log_wake_config_unknown)

    /** PIN 只报填没填，不带位数 */
    @Test
    fun `pin setup reports only whether it is filled in`() {
        val text = wakeConfigText(
            unlockType = UnlockCredential.TYPE_PIN,
            credential = UnlockCredential.Pin("1234"),
            gestureRecordedAtMs = null,
            passwordRequired = true,
            before = DeviceAtStart(screenOn = false, keyguardLocked = true),
        )

        assertEquals(
            uiTextOf(
                R.string.run_log_wake_config,
                uiTextOf(R.string.run_log_wake_config_pin_set, uiTextOf(R.string.settings_wake_unlock_type_pin)),
                yes,
                uiTextOf(R.string.run_log_wake_screen_off),
                uiTextOf(R.string.run_log_wake_keyguard_locked),
            ),
            text,
        )
    }

    @Test
    fun `gesture setup carries the recording time`() {
        val text = wakeConfigText(
            unlockType = UnlockCredential.TYPE_GESTURE,
            credential = UnlockCredential.Gesture("{}"),
            gestureRecordedAtMs = 1_700_000_000_000L,
            passwordRequired = true,
            before = null,
            zone = ZoneOffset.UTC,
        )

        assertEquals(
            uiTextOf(
                R.string.run_log_wake_config,
                uiTextOf(
                    R.string.run_log_wake_config_gesture,
                    uiTextOf(R.string.settings_wake_unlock_type_gesture),
                    "2023-11-14 22:13",
                ),
                yes,
                unknown,
                unknown,
            ),
            text,
        )
    }

    /** 选了手势但没录：已退回无密码，摘要要说清 */
    @Test
    fun `a missing gesture is called out`() {
        val text = wakeConfigText(
            unlockType = UnlockCredential.TYPE_GESTURE,
            credential = UnlockCredential.Swipe,
            gestureRecordedAtMs = null,
            passwordRequired = false,
            before = DeviceAtStart(screenOn = true, keyguardLocked = false),
        )

        assertEquals(
            uiTextOf(
                R.string.run_log_wake_config,
                uiTextOf(R.string.run_log_wake_config_gesture_missing, uiTextOf(R.string.settings_wake_unlock_type_gesture)),
                no,
                uiTextOf(R.string.run_log_wake_screen_on),
                uiTextOf(R.string.run_log_wake_keyguard_unlocked),
            ),
            text,
        )
    }

    @Test
    fun `parseWakeTraceSummary extracts fields and classifies specific unlock causes`() {
        val proximityTrace = """
            +0ms wakeUp wasOn=false display=OFF->ON startScreen=on endScreen=on
            +1200ms replaying gesture after dismiss
            snapshot: mKeyguardOccluded=false bouncer=false screenOn=true display=ON dismiss=none focus=com.miui.pocket.ProximityGuide
        """.trimIndent()
        val summary = parseWakeTraceSummary(proximityTrace)
        assertEquals(true, summary.coldWake)
        assertEquals("off_to_on", summary.initDisplay)
        assertEquals("proximity_guide", summary.focusKind)
        assertEquals(
            uiTextOf(R.string.wake_result_proximity_blocked),
            wakeFailureMessage(WakeResult.CREDENTIAL_REJECTED, UnlockCredential.TYPE_GESTURE, summary),
        )

        val sleptSummary = WakeTraceSummary(endScreen = "off", focusKind = "keyguard")
        assertEquals(
            uiTextOf(R.string.wake_result_screen_slept),
            wakeFailureMessage(WakeResult.CREDENTIAL_REJECTED, UnlockCredential.TYPE_PIN, sleptSummary),
        )

        val occludedSummary = WakeTraceSummary(occluded = true, verify = 0, bouncer = false)
        assertEquals(
            uiTextOf(R.string.wake_result_occluded),
            wakeFailureMessage(WakeResult.CREDENTIAL_REJECTED, UnlockCredential.TYPE_PIN, occludedSummary),
        )

        assertEquals(
            uiTextOf(R.string.wake_result_gesture_rejected),
            wakeFailureMessage(WakeResult.CREDENTIAL_REJECTED, UnlockCredential.TYPE_GESTURE, WakeTraceSummary()),
        )
    }
}
