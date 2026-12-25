package com.aliothmoon.maafw.notification

import androidx.datastore.core.DataStore
import androidx.datastore.preferences.core.Preferences
import androidx.datastore.preferences.core.emptyPreferences
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunEndReason
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Test

/** 一轮结束的播报：手动停不报，到点停要报 */
class NotificationCenterRunTest {

    private val notifier = mockk<RunEventNotifier>(relaxed = true)
    private val external = mockk<ExternalNotificationService>(relaxed = true)
    private val servicePort = FakePrivilegedServicePort()
    private val center = NotificationCenter(
        eventNotifier = notifier,
        external = external,
        settings = mockk(relaxed = true) {
            coEvery { current() } returns NotificationSettings(maskNotificationScreenshotUid = "false")
        },
        recorder = mockk(relaxed = true),
        renderText = UiText::toString,
        servicePort = servicePort,
    )

    @Test
    fun runAlertPostsTheSameSentenceWithoutPush() {
        val message = uiTextOf(R.string.run_log_app_left_display, "pkg")

        center.onRunAlert(message)

        verify(exactly = 1) {
            notifier.notifyRunAlert(uiTextOf(R.string.notification_run_alert_title).toString(), message.toString())
        }
        verify(exactly = 0) { external.send(any(), any()) }
        verify(exactly = 0) { external.sendReport(any(), any(), any()) }
    }

    /** 截图只随「全部完成」那条走；有失败的那轮不带 */
    @Test
    fun screenshotRidesOnlyOnTheCompletionPush() = runTest {
        val shot = NotificationImage(byteArrayOf(1, 2, 3))

        center.onRunFinished(RunEndReason.Ran(ExecutionResult.Completed(emptyList())), screenshot = shot)
        verify(exactly = 1) {
            external.sendReport(
                match { it.status == NotificationReportStatus.SUCCESS },
                shot,
                null,
            )
        }

        center.onRunFinished(
            RunEndReason.Ran(ExecutionResult.CompletedWithFailures(emptyList())),
            screenshot = shot,
        )
        verify(exactly = 1) {
            external.sendReport(
                match { it.status == NotificationReportStatus.PARTIAL },
                null,
                null,
            )
        }
    }

    @Test
    fun manualStopIsNotReported() = runTest {
        center.onRunFinished(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())))

        verify(exactly = 0) { notifier.notifyRunFinished(any(), any(), any()) }
        verify(exactly = 0) { external.sendReport(any(), any(), any()) }
    }

    @Test
    fun stopAtTheTimeLimitIsReportedWithoutPush() = runTest {
        center.onRunFinished(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())), stoppedAtLimit = true)

        verify(exactly = 1) {
            notifier.notifyRunFinished(
                uiTextOf(R.string.notification_event_run_time_limit).toString(),
                uiTextOf(R.string.notification_event_run_time_limit_body).toString(),
                isError = false,
            )
        }
        verify(exactly = 0) { external.send(any(), any()) }
        verify(exactly = 0) { external.sendReport(any(), any(), any()) }
    }

    @Test
    fun serviceDiedBecauseShizukuStoppedUsesSpecificBody() = runTest {
        servicePort.emit(PrivilegedServiceState.Died)

        center.onRunFinished(
            RunEndReason.Ran(ExecutionResult.Failed(uiTextOf(R.string.service_died_shizuku_stopped))),
        )

        verify(exactly = 1) {
            notifier.notifyRunFinished(
                uiTextOf(R.string.notification_event_service_died).toString(),
                uiTextOf(R.string.service_died_shizuku_stopped).toString(),
                isError = true,
            )
        }
    }

    @Test
    fun serviceDiedWithoutShizukuStoppingUsesGenericBody() = runTest {
        servicePort.emit(PrivilegedServiceState.Died)

        center.onRunFinished(
            RunEndReason.Ran(ExecutionResult.Failed(uiTextOf(R.string.msg_fail_privileged_exited))),
        )

        verify(exactly = 1) {
            notifier.notifyRunFinished(
                uiTextOf(R.string.notification_event_service_died).toString(),
                uiTextOf(R.string.notification_event_service_died_body).toString(),
                isError = true,
            )
        }
    }

    @Test
    fun errorTriggerDoesNotInheritSendOnCompleteSwitch() = runTest {
        val ext = mockk<ExternalNotificationService>(relaxed = true)
        val settingsMgr = mockk<NotificationSettingsManager> {
            coEvery { current() } returns NotificationSettings(
                sendOnComplete = "true",
                sendOnError = "false",
                sendOnServiceDied = "false",
            )
        }
        val nc = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = ext,
            settings = settingsMgr,
            recorder = mockk(relaxed = true),
            renderText = UiText::toString,
            servicePort = FakePrivilegedServicePort(),
        )

        nc.onRunFinished(RunEndReason.Ran(ExecutionResult.Failed(uiTextFromFramework("boom"))))
        nc.onRunFinished(RunEndReason.Ran(ExecutionResult.CompletedWithFailures(emptyList())))

        verify(exactly = 0) { ext.send(any(), any(), any()) }
        verify(exactly = 0) { ext.sendReport(any(), any(), any()) }
    }

    @Test
    fun serviceDiedTriggerRemainsIndependentOfSendOnErrorAndSendOnComplete() = runTest {
        val diedPort = mockk<PrivilegedServicePort>(relaxed = true) {
            every { serviceState } returns MutableStateFlow(PrivilegedServiceState.Died)
        }

        // Case 1: sendOnServiceDied=true, sendOnError=false, sendOnComplete=false -> MUST push.
        val extOn = mockk<ExternalNotificationService>(relaxed = true)
        val settingsOn = mockk<NotificationSettingsManager> {
            coEvery { current() } returns NotificationSettings(
                sendOnComplete = "false",
                sendOnError = "false",
                sendOnServiceDied = "true",
            )
        }
        val ncOn = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = extOn,
            settings = settingsOn,
            recorder = mockk(relaxed = true),
            renderText = UiText::toString,
            servicePort = diedPort,
        )
        ncOn.onRunFinished(RunEndReason.Ran(ExecutionResult.Failed(uiTextFromFramework("service died"))))
        verify(exactly = 1) {
            extOn.sendReport(
                match { it.status == NotificationReportStatus.SERVICE_DIED },
                null,
                null,
            )
        }

        // Case 2: sendOnServiceDied=false, sendOnError=true, sendOnComplete=true -> MUST NOT push.
        val extOff = mockk<ExternalNotificationService>(relaxed = true)
        val settingsOff = mockk<NotificationSettingsManager> {
            coEvery { current() } returns NotificationSettings(
                sendOnComplete = "true",
                sendOnError = "true",
                sendOnServiceDied = "false",
            )
        }
        val ncOff = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = extOff,
            settings = settingsOff,
            recorder = mockk(relaxed = true),
            renderText = UiText::toString,
            servicePort = diedPort,
        )
        ncOff.onRunFinished(RunEndReason.Ran(ExecutionResult.Failed(uiTextFromFramework("service died"))))
        verify(exactly = 0) { extOff.send(any(), any(), any()) }
        verify(exactly = 0) { extOff.sendReport(any(), any(), any()) }
    }

    @Test
    fun atomicSchemaTransformPreservesConcurrentFieldUpdates() = runTest {
        val state = MutableStateFlow(emptyPreferences())
        val editMutex = Mutex()
        val dataStore = object : DataStore<Preferences> {
            override val data: Flow<Preferences> = state
            override suspend fun updateData(transform: suspend (t: Preferences) -> Preferences): Preferences =
                editMutex.withLock {
                    val updated = transform(state.value)
                    state.value = updated
                    updated
                }
        }

        val jobs = listOf(
            async {
                delay(5)
                with(NotificationSettingsSchema) {
                    dataStore.update { it.copy(sendOnComplete = "false") }
                }
            },
            async {
                delay(5)
                with(NotificationSettingsSchema) {
                    dataStore.update { it.copy(sendOnError = "false") }
                }
            },
            async {
                delay(5)
                with(NotificationSettingsSchema) {
                    dataStore.update { it.copy(sendOnServiceDied = "true") }
                }
            },
            async {
                delay(5)
                with(NotificationSettingsSchema) {
                    dataStore.update { it.copy(enabledProviders = "telegram,discord") }
                }
            },
        )
        jobs.awaitAll()

        val finalSettings = with(NotificationSettingsSchema) { dataStore.flow.first() }
        assertEquals("false", finalSettings.sendOnComplete)
        assertEquals("false", finalSettings.sendOnError)
        assertEquals("true", finalSettings.sendOnServiceDied)
        assertEquals("telegram,discord", finalSettings.enabledProviders)
    }
}
