package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.ai.SecretCipher
import com.aliothmoon.maafw.notification.provider.DeliveryAbortedByGuardException
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.aliothmoon.maafw.notification.provider.WeChatClawBotProvider
import com.aliothmoon.maafw.notification.qqbot.QqBotKeyValueStore
import com.aliothmoon.maafw.notification.remote.RemoteCommandEngine
import com.aliothmoon.maafw.notification.remote.wechat.WeChatClawBotApiClient
import com.aliothmoon.maafw.notification.remote.wechat.WeChatCommandListener
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSecretStore
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSendResult
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionController
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionPhase
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionSnapshot
import com.aliothmoon.maafw.notification.remote.wechat.WeChatUpdatesResult
import com.aliothmoon.maafw.security.CredentialCipher
import com.aliothmoon.maafw.util.HttpClientHelper
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class Unit5StarOrderAndWeChatSyncTest {

    private class InMemoryKvStore : QqBotKeyValueStore {
        private val map = LinkedHashMap<String, String>()
        override fun getString(key: String): String? = map[key]
        override fun putString(key: String, value: String): Boolean {
            map[key] = value
            return true
        }
        override fun remove(key: String): Boolean {
            map.remove(key)
            return true
        }
    }

    private class PassThroughCipher(var failOnEncrypt: Boolean = false) : SecretCipher {
        override fun encrypt(plaintext: String): String {
            if (failOnEncrypt) throw IllegalStateException("simulated keystore write error")
            return "enc:$plaintext"
        }
        override fun decrypt(sealed: String): String = sealed.removePrefix("enc:")
    }

    // ------------------------------------------------------------------
    // #632 Star-Order Hourly Reminder
    // ------------------------------------------------------------------

    @Test
    fun `evaluateTick honors 5s early skew, 60s stale cutoff and per-hour dedup`() {
        val baseHour = 500_000L // arbitrary epoch hour
        val hourStartMs = baseHour * StarOrderReminderScheduler.HOUR_MS

        // 5 seconds early -> valid for next hour
        assertEquals(
            StarOrderTickDecision.Fire(baseHour),
            StarOrderReminderScheduler.evaluateTick(hourStartMs - 5_000L, null),
        )
        // 6 seconds early -> Wait
        assertTrue(
            StarOrderReminderScheduler.evaluateTick(hourStartMs - 6_000L, null) is StarOrderTickDecision.Wait,
        )
        // Exact top-of-hour & 59.999s after -> Fire
        assertEquals(
            StarOrderTickDecision.Fire(baseHour),
            StarOrderReminderScheduler.evaluateTick(hourStartMs, null),
        )
        assertEquals(
            StarOrderTickDecision.Fire(baseHour),
            StarOrderReminderScheduler.evaluateTick(hourStartMs + 59_999L, null),
        )
        // Already fired this hour -> AlreadyFired
        assertEquals(
            StarOrderTickDecision.AlreadyFired,
            StarOrderReminderScheduler.evaluateTick(hourStartMs + 5_000L, baseHour),
        )
        // Delayed >= 60s -> SkipStale (never backfill stale reminders)
        assertEquals(
            StarOrderTickDecision.SkipStale,
            StarOrderReminderScheduler.evaluateTick(hourStartMs + 60_000L, null),
        )
    }

    @Test
    fun `checkAndFireIfDue respects mute-local-only, external toggle, and 60s staleness`() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                starOrderReminderEnabled = "true",
                starOrderReminderMuted = "true",
                starOrderExternalNotifyEnabled = "true",
            ),
        )
        val settingsManager = mockk<NotificationSettingsManager>()
        every { settingsManager.settings } returns settingsFlow
        coEvery { settingsManager.current() } answers { settingsFlow.value }

        val eventNotifier = mockk<RunEventNotifier>(relaxed = true)
        val externalService = mockk<ExternalNotificationService>(relaxed = true)
        var chimeCount = 0

        val scheduler = StarOrderReminderScheduler(
            settingsManager = settingsManager,
            eventNotifier = eventNotifier,
            externalService = externalService,
            renderText = { "star-order-text" },
            appScope = backgroundScope,
            playLocalChime = { chimeCount++ },
        )

        val hourMs = 500_001L * StarOrderReminderScheduler.HOUR_MS
        // Muted: local notification posted with muted=true, local chime skipped, external push STILL sent
        assertTrue(scheduler.checkAndFireIfDue(hourMs + 2_000L))
        assertEquals(0, chimeCount)
        verify(exactly = 1) { eventNotifier.notifyStarOrder("star-order-text", "star-order-text", true) }
        verify(exactly = 1) {
            externalService.sendReport(
                match { it.status == NotificationReportStatus.STAR_ORDER },
                isNull(),
                isNull(),
            )
        }

        // Duplicate tick in same hour -> suppressed
        assertFalse(scheduler.checkAndFireIfDue(hourMs + 10_000L))

        // Next hour unmuted, external disabled -> local chime plays, no extra external push
        settingsFlow.value = settingsFlow.value.copy(
            starOrderReminderMuted = "false",
            starOrderExternalNotifyEnabled = "false",
        )
        val nextHourMs = 500_002L * StarOrderReminderScheduler.HOUR_MS
        assertTrue(scheduler.checkAndFireIfDue(nextHourMs))
        assertEquals(1, chimeCount)
        verify(exactly = 1) { eventNotifier.notifyStarOrder("star-order-text", "star-order-text", false) }
        verify(exactly = 1) {
            externalService.sendReport(
                match { it.status == NotificationReportStatus.STAR_ORDER },
                isNull(),
                isNull(),
            )
        }

        // Hour after delayed >= 60s -> skipped completely
        val staleHourMs = 500_003L * StarOrderReminderScheduler.HOUR_MS + 65_000L
        assertFalse(scheduler.checkAndFireIfDue(staleHourMs))
        assertEquals(1, chimeCount)
    }

    // ------------------------------------------------------------------
    // #1098 E4 WeChat ClawBot Session Sync
    // ------------------------------------------------------------------

    @Test
    fun `WeChatSessionController invalidates binding on credential write failure and never revives on refresh`() {
        val kv = InMemoryKvStore()
        val cipher = PassThroughCipher()
        val secretStore = WeChatSecretStore(kv, cipher)
        val controller = WeChatSessionController(secretStore)

        assertTrue(controller.saveToken("valid-token-1"))
        assertEquals(WeChatSessionPhase.BOUND, controller.snapshot.value.phase)
        assertTrue(controller.snapshot.value.hasToken)
        val vBound = controller.snapshot.value.version

        assertTrue(controller.beginRebind())
        assertEquals(WeChatSessionPhase.REBINDING, controller.snapshot.value.phase)

        // Simulate keystore write failure during rebind
        cipher.failOnEncrypt = true
        assertFalse(controller.saveToken("new-token-fails"))
        val errSnap = controller.snapshot.value
        assertEquals(WeChatSessionPhase.ERROR, errSnap.phase)
        assertFalse(errSnap.hasToken)
        assertFalse(errSnap.rebindActive)
        assertTrue(errSnap.version > vBound)
        assertTrue(errSnap.canDeleteBinding)

        // Refresh must NOT revive stale binding
        val refreshed = controller.refreshSnapshot()
        assertEquals(WeChatSessionPhase.ERROR, refreshed.phase)
        assertFalse(refreshed.hasToken)
    }

    @Test
    fun `WeChatSessionController exits rebind on pause or account switch and drops out-of-order snapshots`() {
        val secretStore = WeChatSecretStore(InMemoryKvStore(), PassThroughCipher())
        val controller = WeChatSessionController(secretStore)

        controller.syncFromSettings(
            NotificationSettings(
                wechatApiBaseUrl = "https://claw.example.com/v1",
                wechatOwnerUserId = "owner_alpha",
            ),
        )
        assertTrue(controller.saveToken("tok-alpha"))
        assertEquals("claw.example.com", controller.snapshot.value.host)
        assertEquals("ow***ha", controller.snapshot.value.maskedOwnerId)

        // Enter rebind, then switch owner account -> exits rebind automatically
        assertTrue(controller.beginRebind())
        assertTrue(controller.snapshot.value.rebindActive)
        controller.syncFromSettings(
            NotificationSettings(
                wechatApiBaseUrl = "https://claw.example.com/v1",
                wechatOwnerUserId = "owner_beta",
            ),
        )
        assertFalse(controller.snapshot.value.rebindActive)
        assertEquals(WeChatSessionPhase.BOUND, controller.snapshot.value.phase)
        assertTrue(controller.snapshot.value.canDeleteBinding)

        // Enter rebind, then pause channel -> exits rebind, phase becomes PAUSED, saveToken returns false
        assertTrue(controller.beginRebind())
        controller.syncFromSettings(
            NotificationSettings(
                wechatApiBaseUrl = "https://claw.example.com/v1",
                wechatOwnerUserId = "owner_beta",
                pausedAutoProviders = WeChatSessionController.PROVIDER_ID,
            ),
        )
        assertFalse(controller.snapshot.value.rebindActive)
        assertEquals(WeChatSessionPhase.PAUSED, controller.snapshot.value.phase)
        assertTrue(controller.snapshot.value.canDeleteBinding)
        val fpBeforePausedSave = controller.snapshot.value.tokenFingerprint
        assertFalse(controller.saveToken("tok-while-paused"))
        assertEquals(WeChatSessionPhase.PAUSED, controller.snapshot.value.phase)
        // P1 #1 regression: paused saveToken must not overwrite existing stored credential
        assertEquals("tok-alpha", secretStore.readBotToken())
        assertEquals(fpBeforePausedSave, controller.snapshot.value.tokenFingerprint)

        // Out-of-order stale snapshot must be ignored
        val currentVersion = controller.snapshot.value.version
        val stale = WeChatSessionSnapshot(
            version = currentVersion - 1,
            phase = WeChatSessionPhase.UNBOUND,
        )
        assertFalse(controller.applyExternalSnapshot(stale))
        assertEquals(currentVersion, controller.snapshot.value.version)
    }

    // ------------------------------------------------------------------
    // #681 WeChatClawBotProvider & RunPermit Fingerprint
    // ------------------------------------------------------------------

    @Test
    fun `WeChatClawBotProvider enforces deliveryGuard per chunk and syncs REVOKED`() = runTest {
        val secretStore = WeChatSecretStore(InMemoryKvStore(), PassThroughCipher())
        val controller = WeChatSessionController(secretStore)
        assertTrue(controller.saveToken("secret-tok"))

        val settingsManager = mockk<NotificationSettingsManager>()
        val settings = NotificationSettings(
            wechatApiBaseUrl = "https://claw.example.com",
            wechatOwnerUserId = "user_001",
        )
        coEvery { settingsManager.current() } returns settings

        val apiClient = mockk<WeChatClawBotApiClient>()
        coEvery { apiClient.sendMessage(any(), any(), any(), any(), any()) } returns WeChatSendResult(ok = true, messageId = "m1")

        val provider = WeChatClawBotProvider(apiClient, settingsManager, secretStore, controller)
        val longReport = NotificationReport(
            status = NotificationReportStatus.STAR_ORDER,
            datePrefix = "12-20",
            title = "Star Order",
            summary = "A".repeat(2200),
            logTail = List(60) { idx -> "Line $idx: " + "X".repeat(50) },
        )

        // Abort on second chunk (segmentIndex == 1) and enforce R1 noRedirectNoRetry=true when deliveryGuard is present
        var aborted = false
        try {
            provider.send(
                report = longReport,
                frozenSettings = settings,
                deliveryGuard = NotificationDeliveryGuard { seg -> seg == 0 },
            )
        } catch (_: DeliveryAbortedByGuardException) {
            aborted = true
        }
        assertTrue(aborted)
        coVerify(exactly = 1) { apiClient.sendMessage(any(), any(), any(), any(), eq(true)) }

        // Remote REVOKED transitions controller to REVOKED
        coEvery { apiClient.sendMessage(any(), any(), any(), any(), any()) } returns WeChatSendResult(
            ok = false,
            revoked = true,
            errorCode = "revoked",
        )
        val revRes = provider.send(
            report = NotificationReport(
                status = NotificationReportStatus.STAR_ORDER,
                datePrefix = "12-20",
                title = "Star Order",
                summary = "short",
            ),
            frozenSettings = settings,
        )
        assertTrue(revRes is NotificationSendResult.Failed)
        assertEquals(WeChatSessionPhase.REVOKED, controller.snapshot.value.phase)

        // P1 #2 regression: failure on chunk 2 reports DeliveryEvidence.Partial(1, total)
        var callCount = 0
        coEvery { apiClient.sendMessage(any(), any(), any(), any(), any()) } answers {
            callCount++
            if (callCount == 1) {
                WeChatSendResult(ok = true, messageId = "m_chunk_1")
            } else {
                WeChatSendResult(ok = false, errorCode = "errcode_500")
            }
        }
        val partialRes = provider.send(report = longReport, frozenSettings = settings)
        assertTrue(partialRes is NotificationSendResult.Failed)
        val evidence = partialRes.toEvidence()
        assertTrue(evidence is DeliveryEvidence.Partial)
        assertEquals(1, (evidence as DeliveryEvidence.Partial).acceptedSegments)
    }

    @OptIn(ExperimentalCoroutinesApi::class)
    @Test
    fun `WeChatCommandListener restarts polling and clears REVOKED on in-place token rebind with same host and owner`() = runTest {
        val secretStore = WeChatSecretStore(InMemoryKvStore(), PassThroughCipher())
        val controller = WeChatSessionController(secretStore)
        assertTrue(controller.saveToken("old-token"))

        val settings = NotificationSettings(
            wechatCommandListenerEnabled = "true",
            wechatApiBaseUrl = "https://claw.example.com",
            wechatOwnerUserId = "owner_same",
        )
        val settingsFlow = MutableStateFlow(settings)
        val settingsManager = mockk<NotificationSettingsManager>()
        every { settingsManager.settings } returns settingsFlow
        coEvery { settingsManager.current() } answers { settingsFlow.value }

        val revokedFetched = CompletableDeferred<Unit>()
        val reboundFetched = CompletableDeferred<Unit>()
        val apiClient = mockk<WeChatClawBotApiClient>()
        coEvery { apiClient.fetchUpdates(any(), eq("old-token"), any()) } answers {
            revokedFetched.complete(Unit)
            WeChatUpdatesResult(ok = false, nextCursor = "", revoked = true, httpCode = 401)
        }
        coEvery { apiClient.fetchUpdates(any(), eq("new-rebound-token"), any()) } answers {
            reboundFetched.complete(Unit)
            WeChatUpdatesResult(ok = true, nextCursor = "cursor-2", httpCode = 200)
        }

        val listener = WeChatCommandListener(
            apiClient = apiClient,
            secretStore = secretStore,
            settingsManager = settingsManager,
            engine = mockk<RemoteCommandEngine>(relaxed = true),
            appScope = backgroundScope,
            pollIntervalMs = 50L,
            sessionController = controller,
        )
        try {
            listener.startWatching()
            runCurrent()
            revokedFetched.await()
            runCurrent()

            assertTrue(listener.bindingSuspended.value)
            assertFalse(listener.running.value)
            assertEquals(WeChatSessionPhase.REVOKED, controller.snapshot.value.phase)

            // Same host & owner, in-place token rebind (hasToken stays true -> true)
            assertTrue(controller.saveToken("new-rebound-token"))
            runCurrent()
            reboundFetched.await()

            assertFalse(listener.bindingSuspended.value)
            assertTrue(listener.running.value)
            assertEquals(WeChatSessionPhase.BOUND, controller.snapshot.value.phase)
            coVerify(atLeast = 1) { apiClient.fetchUpdates(any(), eq("new-rebound-token"), any()) }
        } finally {
            listener.stop()
        }
    }

    @Test
    fun `WeChatClawBotApiClient routes sendMessage through postNoRedirectNoRetry when requested`() = runTest {
        val httpClient = mockk<HttpClientHelper>()
        fun okResponse(url: String): Response = Response.Builder()
            .request(Request.Builder().url(url).build())
            .protocol(Protocol.HTTP_1_1)
            .code(200)
            .message("OK")
            .body("""{"message_id":"msg_ok"}""".toResponseBody("application/json".toMediaType()))
            .build()
        coEvery { httpClient.postNoRedirectNoRetry(any(), any(), any(), any()) } answers {
            okResponse("https://claw.example.com/sendmessage")
        }
        coEvery { httpClient.post(any(), any(), any(), any()) } answers {
            okResponse("https://claw.example.com/sendmessage")
        }

        val client = WeChatClawBotApiClient(httpClient)
        val autoRes = client.sendMessage(
            baseUrl = "https://claw.example.com",
            botToken = "tok-auto",
            recipientId = "user_1",
            text = "hello",
            noRedirectNoRetry = true,
        )
        assertTrue(autoRes.ok)
        coVerify(exactly = 1) { httpClient.postNoRedirectNoRetry(any(), any(), any(), any()) }
        coVerify(exactly = 0) { httpClient.post(any(), any(), any(), any()) }

        val manualRes = client.sendMessage(
            baseUrl = "https://claw.example.com",
            botToken = "tok-manual",
            recipientId = "user_1",
            text = "hello",
            noRedirectNoRetry = false,
        )
        assertTrue(manualRes.ok)
        coVerify(exactly = 1) { httpClient.post(any(), any(), any(), any()) }
    }

    @Test
    fun `NotificationSettingsManager preserves undecrypted ciphertext across migration and value write`() {
        val cipherA = CredentialCipher.inMemoryForTest()
        val cipherB = CredentialCipher.inMemoryForTest()
        val encryptedWithA = cipherA.encrypt("smtp-secret-from-a")
        val stored = NotificationSettings(
            smtpPassword = encryptedWithA,
            serverChanSendKey = "SCT_LEGACY_PLAIN",
        )

        val migrated = NotificationSettingsManager.migrateStoredSecrets(stored, cipherB)
        assertTrue(cipherB.isEncrypted(migrated.serverChanSendKey))
        assertEquals("SCT_LEGACY_PLAIN", cipherB.decrypt(migrated.serverChanSendKey))
        assertEquals(encryptedWithA, migrated.smtpPassword)

        val written = NotificationSettingsManager.mergeForWrite(
            stored = stored,
            nextPlain = NotificationSettings(smtpPassword = "", barkSendKey = "BARK_NEW"),
            cipher = cipherB,
        )
        assertTrue(cipherB.isEncrypted(written.barkSendKey))
        assertEquals("BARK_NEW", cipherB.decrypt(written.barkSendKey))
        assertEquals(encryptedWithA, written.smtpPassword)
    }

    @Test
    fun `WeChatClawBot is registered in catalog and destinationFingerprint tracks all fields`() {
        assertTrue(WeChatSessionController.PROVIDER_ID in NOTIFICATION_PROVIDER_ORDER)
        val base = NotificationSettings(
            wechatApiBaseUrl = "https://claw.example.com",
            wechatOwnerUserId = "user_a",
        )
        val fp1 = NotificationRunPermit.destinationFingerprint(WeChatSessionController.PROVIDER_ID, base) { "fp1" }
        val fp2 = NotificationRunPermit.destinationFingerprint(WeChatSessionController.PROVIDER_ID, base) { "fp2" }
        val fp3 = NotificationRunPermit.destinationFingerprint(
            WeChatSessionController.PROVIDER_ID,
            base.copy(wechatOwnerUserId = "user_b"),
        ) { "fp1" }
        assertNotEquals(fp1, fp2)
        assertNotEquals(fp1, fp3)
    }
}
