package com.aliothmoon.maafw.notification

import kotlinx.coroutines.launch

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.provider.CustomWebhookProvider
import com.aliothmoon.maafw.notification.provider.DeliveryAbortedByGuardException
import com.aliothmoon.maafw.notification.provider.NotificationProvider
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.aliothmoon.maafw.notification.qqbot.QqBotApiClient
import com.aliothmoon.maafw.notification.qqbot.QqBotCredentials
import com.aliothmoon.maafw.notification.qqbot.QqBotMarkdownMode
import com.aliothmoon.maafw.notification.qqbot.QqBotTokenManager
import com.aliothmoon.maafw.notification.qqbot.QqBotTokenResult
import com.aliothmoon.maafw.notification.remote.wechat.WeChatClawBotApiClient
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.runner.ActiveExecution
import com.aliothmoon.maafw.runner.DiscardingRunJournal
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.util.HttpClientHelper
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.util.concurrent.atomic.AtomicInteger

/**
 * Unit 3 回归单测：
 * - #859 无渔获 5 分钟预警按 `(executionId, task, cycle, rev)` 去重与重武装
 * - #921/#960 璀璨鱼即时外推
 * - #950 伐木定时汇报 & #881 星海集市大桥垂钓定时汇报
 * - #1065 (R1) QQBot 获 token 前/分段前门控 & CustomWebhook 自动投递禁重定向/禁重试
 * - #1066 (R2) 策略修订号与任务归属双检
 * - #1074 (R3) 显式/旧版索引收件人分域与跨类型去重
 * - #1076 (R4) 手动测试回执吊销（恢复原值不复活，自动推送不覆写）
 * - #1082 (R5) 微信 ClawBot 1800 Unicode 标量上限 `weixin_too_long` 预校验与 DeliveryEvidence
 */
class NotificationUnit3ParityTest {

    private class CapturingProvider(override val id: String) : NotificationProvider {
        val reports = mutableListOf<NotificationReport>()
        override suspend fun send(title: String, content: String): NotificationSendResult =
            NotificationSendResult.Success

        override suspend fun send(
            report: NotificationReport,
            image: NotificationImage?,
            frozenSettings: NotificationSettings?,
            canAttachImage: (suspend () -> Boolean)?,
        ): NotificationSendResult {
            reports += report
            return NotificationSendResult.Success
        }
    }

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    private fun renderStub(uiText: UiText): String = when (uiText) {
        is UiText.Resource -> "res#${uiText.resId}(${uiText.args.joinToString(",")})"
        else -> uiText.toString()
    }

    @Test
    fun noCatchAlert_dedupsPerCycleAndRearmsOnPolicyRevision() = runTest {
        var settings = NotificationSettings(
            enabledProviders = "ServerChan",
            serverChanSendKey = "SCT_TEST",
            noCatchNotifyEnabled = "true",
        )
        val settingsManager = mockk<NotificationSettingsManager>()
        coEvery { settingsManager.current() } answers { settings }
        val provider = CapturingProvider("ServerChan")
        val external = ExternalNotificationService(settingsManager, listOf(provider), this)
        val center = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = external,
            settings = settingsManager,
            recorder = mockk(relaxed = true),
            renderText = ::renderStub,
            servicePort = FakePrivilegedServicePort(),
            clock = { 10_000L },
        )
        val permit = center.createRunPermit("run-1", startedAtMs = 1_000L)
        val meta = RunNotificationMeta(executionId = "run-1", startedAtMs = 1_000L)
        val event = NotificationRuntimeEvent.NoCatchAlert(
            task = "coastal_fishing",
            mode = "coastal",
            active = true,
            cycle = 0,
            elapsedSeconds = 305,
        )

        assertTrue(center.onNoCatchAlert(permit, meta, event))
        // 同 cycle 重复触发被去重
        assertFalse(center.onNoCatchAlert(permit, meta, event))
        assertEquals(1, provider.reports.size)
        assertEquals(NotificationReportStatus.NO_CATCH_ALERT, provider.reports.single().status)

        // 开关切换导致策略修订号递增 -> 重新武装
        center.policyRevisions.bumpNoCatch()
        assertTrue(center.onNoCatchAlert(permit, meta, event))
        assertEquals(2, provider.reports.size)
    }

    @Test
    fun radiantCatch_pushesImmediatelyWhenEnabledAndSkipsWhenDisabled() = runTest {
        var settings = NotificationSettings(
            enabledProviders = "ServerChan",
            serverChanSendKey = "SCT_TEST",
            radiantCatchNotifyEnabled = "true",
        )
        val settingsManager = mockk<NotificationSettingsManager>()
        coEvery { settingsManager.current() } answers { settings }
        val provider = CapturingProvider("ServerChan")
        val external = ExternalNotificationService(settingsManager, listOf(provider), this)
        val center = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = external,
            settings = settingsManager,
            recorder = mockk(relaxed = true),
            renderText = ::renderStub,
            servicePort = FakePrivilegedServicePort(),
            clock = { 20_000L },
        )
        val permit = center.createRunPermit("run-2", startedAtMs = 1_000L)
        val meta = RunNotificationMeta(executionId = "run-2", startedAtMs = 1_000L)
        val event = NotificationRuntimeEvent.RadiantCatch(
            task = "inland_lake_fishing",
            mode = "pond",
            fishName = "GoldenKoi",
            castIndex = 5,
        )

        assertTrue(center.onRadiantCatch(permit, meta, event))
        assertEquals(1, provider.reports.size)
        assertEquals(NotificationReportStatus.RADIANT_CATCH, provider.reports.single().status)

        settings = settings.copy(radiantCatchNotifyEnabled = "false")
        assertFalse(center.onRadiantCatch(permit, meta, event))
        assertEquals(1, provider.reports.size)
    }

    @Test
    fun woodcuttingAndBazaarTicks_enforceTaskOwnershipAndPolicyRevision() = runTest {
        val settings = NotificationSettings(
            enabledProviders = "ServerChan",
            serverChanSendKey = "SCT_TEST",
            woodcuttingIntervalNotifyEnabled = "true",
            woodcuttingIntervalMinutes = "10",
            bazaarFishingIntervalNotifyEnabled = "true",
            bazaarFishingIntervalMinutes = "10",
        )
        val settingsManager = mockk<NotificationSettingsManager>()
        coEvery { settingsManager.current() } returns settings
        val provider = CapturingProvider("ServerChan")
        val external = ExternalNotificationService(settingsManager, listOf(provider), this)
        val center = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = external,
            settings = settingsManager,
            recorder = mockk(relaxed = true),
            renderText = ::renderStub,
            servicePort = FakePrivilegedServicePort(),
            clock = { 1_000_000L },
        )
        val permit = center.createRunPermit("run-3", startedAtMs = 100_000L)
        val meta = RunNotificationMeta(executionId = "run-3", startedAtMs = 100_000L)

        val woodExec = ActiveExecution(
            executionId = "run-3",
            runConfigurationId = RunConfigurationId("c1"),
            currentTaskName = "PetitAutoWoodcutting",
            completedTaskCount = 0,
            totalTaskCount = 1,
            taskResults = emptyList(),
        )
        val bazaarExec = woodExec.copy(currentTaskName = "PetitBazaarBridgeFishing")

        // 任务归属错配时被拦截
        assertNull(center.onWoodcuttingProgressTick(permit, meta, 12, activeExecution = bazaarExec, lastSentAtMs = 100_000L))
        assertNull(center.onBazaarFishingProgressTick(permit, meta, activeExecution = woodExec, lastSentAtMs = 100_000L))

        // 策略修订号过期时被拦截 (R2 #1066)
        val staleWoodRev = center.policyRevisions.current.woodcuttingRev
        center.policyRevisions.bumpWoodcutting()
        assertNull(
            center.onWoodcuttingProgressTick(
                permit = permit,
                runMeta = meta,
                confirmedCount = 12,
                activeExecution = woodExec,
                lastSentAtMs = 100_000L,
                expectedPolicyRevision = staleWoodRev,
            ),
        )

        // 任务归属 + 修订号均匹配时正常发送
        val freshWoodRev = center.policyRevisions.current.woodcuttingRev
        assertNotNull(
            center.onWoodcuttingProgressTick(
                permit = permit,
                runMeta = meta,
                confirmedCount = 12,
                activeExecution = woodExec,
                lastSentAtMs = 100_000L,
                expectedPolicyRevision = freshWoodRev,
            ),
        )
        assertNotNull(
            center.onBazaarFishingProgressTick(
                permit = permit,
                runMeta = meta,
                activeExecution = bazaarExec,
                lastSentAtMs = 100_000L,
                expectedPolicyRevision = center.policyRevisions.current.bazaarRev,
            ),
        )
        assertEquals(2, provider.reports.size)
    }

    @Test
    fun qqBotApiClient_abortsBeforeTokenFetchWhenGuardRevoked() = runTest {
        val httpClient = mockk<HttpClientHelper>(relaxed = true)
        val tokenManager = mockk<QqBotTokenManager>()
        val apiClient = QqBotApiClient(httpClient, tokenManager)
        val creds = QqBotCredentials("app1", "secret1", "fp1")

        var aborted = false
        try {
            apiClient.sendC2CMessage(
                credentials = creds,
                targetOpenId = "openid_1",
                markdownContent = "hi",
                plainContent = "hi",
                markdownMode = QqBotMarkdownMode.PLAIN,
                deliveryGuard = NotificationDeliveryGuard { false },
            )
        } catch (_: DeliveryAbortedByGuardException) {
            aborted = true
        }
        assertTrue(aborted)
        coVerify(exactly = 0) { tokenManager.getAccessToken(any(), any()) }
    }

    @Test
    fun customWebhook_usesNoRedirectNoRetryOnAutomaticDelivery() = runTest {
        val settings = NotificationSettings(
            customWebhookUrl = "https://example.invalid/hook",
            customWebhookBody = "{\"t\":\"{title}\"}",
        )
        val settingsManager = mockk<NotificationSettingsManager>()
        coEvery { settingsManager.current() } returns settings
        val httpClient = mockk<HttpClientHelper>()
        val okResp = Response.Builder()
            .request(Request.Builder().url("https://example.invalid/hook").build())
            .protocol(Protocol.HTTP_1_1)
            .code(200)
            .message("OK")
            .body("ok".toResponseBody("text/plain".toMediaType()))
            .build()
        coEvery { httpClient.postNoRedirectNoRetry(any(), any(), any(), any()) } returns okResp

        val provider = CustomWebhookProvider(httpClient, settingsManager)
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            title = "Done",
            summary = "All good",
        )
        val res = provider.send(
            report = report,
            frozenSettings = settings,
            deliveryGuard = NotificationDeliveryGuard { true },
        )
        assertEquals(NotificationSendResult.Success, res)
        coVerify(exactly = 1) { httpClient.postNoRedirectNoRetry(any(), any(), any(), any()) }
        coVerify(exactly = 0) { httpClient.post(any(), any(), any(), any()) }
    }

    @Test
    fun recipientIdentity_separatesExplicitAndLegacyDomainsAndDeduplicates() {
        val explicitCollision = RecipientIdentity.fromExplicitOrLegacy("__legacy_channel_idx_0__", 0)
        val legacyZero = RecipientIdentity.fromExplicitOrLegacy("", 0)
        assertTrue(explicitCollision is RecipientIdentity.Explicit)
        assertTrue(legacyZero is RecipientIdentity.LegacyIndex)
        assertFalse(explicitCollision.canonicalKey == legacyZero.canonicalKey)

        val deduped = RecipientIdentity.deduplicate(listOf("ch1", "ch1", "", "")) { idx, raw ->
            RecipientIdentity.fromExplicitOrLegacy(raw, idx)
        }
        assertEquals(3, deduped.size)
        assertEquals("__explicit__:ch1", deduped[0].first.canonicalKey)
        assertEquals("__legacy_channel_idx_2__", deduped[1].first.canonicalKey)
        assertEquals("__legacy_channel_idx_3__", deduped[2].first.canonicalKey)
    }

    @Test
    fun manualTestReceiptTracker_revokesOnEditNeverRestoresOnRevertAndIgnoresAutoPush() {
        val now = AtomicInteger(1000)
        val tracker = ManualTestReceiptTracker(clock = { now.addAndGet(100).toLong() })

        val gen1 = tracker.beginManualTest(listOf("ServerChan"))
        assertTrue(tracker.recordManualTestResult("ServerChan", gen1, DeliveryEvidence.Accepted))
        assertNotNull(tracker.receiptFor("ServerChan"))

        // 修改凭据 -> 吊销回执
        val s1 = NotificationSettings(serverChanSendKey = "KEY_A")
        val s2 = NotificationSettings(serverChanSendKey = "KEY_B")
        tracker.revokeChangedProviders(s1, s2, listOf("ServerChan"))
        assertNull(tracker.receiptFor("ServerChan"))

        // 改回旧值 -> 绝不自动恢复，旧代数回执也不能再写入
        tracker.revokeChangedProviders(s2, s1, listOf("ServerChan"))
        assertNull(tracker.receiptFor("ServerChan"))
        assertFalse(tracker.recordManualTestResult("ServerChan", gen1, DeliveryEvidence.Accepted))

        // 发起新手动测试 -> 生成新回执
        val gen2 = tracker.beginManualTest(listOf("ServerChan"))
        assertTrue(tracker.recordManualTestResult("ServerChan", gen2, DeliveryEvidence.Accepted))
        assertEquals(gen2, tracker.receiptFor("ServerChan")?.generation)
    }

    @Test
    fun weChatClawBot_rejectsOver1800UnicodeScalarsWithoutNetworkCall() = runTest {
        val httpClient = mockk<HttpClientHelper>(relaxed = true)
        val client = WeChatClawBotApiClient(httpClient)
        // 1801 个 emoji（每个占 2 个 UTF-16 code units，但按 Unicode 标量值计数为 1801 > 1800）
        val overLimitText = "\uD83D\uDE00".repeat(1801)
        val res = client.sendMessage(
            baseUrl = "https://clawbot.invalid",
            botToken = "tok_redacted",
            recipientId = "user_1",
            text = overLimitText,
        )
        assertFalse(res.ok)
        assertEquals(WeChatClawBotApiClient.ERROR_CODE_TOO_LONG, res.errorCode)
        assertEquals(DeliveryEvidence.Failed("weixin_too_long"), res.evidence)
        coVerify(exactly = 0) { httpClient.post(any(), any(), any(), any()) }
    }

    @Test
    fun liveRunMetrics_dispatchesNumericCountersForNoCatchAndRadiantEvents() = runTest {
        val collected = mutableListOf<NotificationRuntimeEvent>()
        val job = backgroundScope.launch {
            NotificationRuntimeEventBus.events.collect { collected.add(it) }
        }
        try {
            kotlinx.coroutines.yield()
            val p1 = com.aliothmoon.maafw.runner.parsePetitMetricLine(
                """@@PETIT:METRIC@@ {"phase":"fishing_no_catch_alert","task":"PetitInlandLakeFishing","mode":"pond","active":true,"cycle":3,"elapsed_s":312.5}""",
            )
            val p2 = com.aliothmoon.maafw.runner.parsePetitMetricLine(
                """@@PETIT:METRIC@@ {"phase":"fishing_radiant_catch","task":"PetitInlandLakeFishing","mode":"pond","fish_name":"金鲤","cast_index":17}""",
            )
            assertNotNull(p1)
            assertNotNull(p2)
            com.aliothmoon.maafw.runner.LiveRunMetricsBus.recordMetric(p1!!)
            com.aliothmoon.maafw.runner.LiveRunMetricsBus.recordMetric(p2!!)
            kotlinx.coroutines.yield()
            val noCatch = collected.filterIsInstance<NotificationRuntimeEvent.NoCatchAlert>().lastOrNull()
            assertNotNull(noCatch)
            assertEquals("PetitInlandLakeFishing", noCatch!!.task)
            assertTrue(noCatch.active)
            assertEquals(3, noCatch.cycle)
            assertEquals(312, noCatch.elapsedSeconds)

            val radiant = collected.filterIsInstance<NotificationRuntimeEvent.RadiantCatch>().lastOrNull()
            assertNotNull(radiant)
            assertEquals("PetitInlandLakeFishing", radiant!!.task)
            assertEquals("金鲤", radiant.fishName)
            assertEquals(17, radiant.castIndex)
        } finally {
            job.cancel()
        }
    }

    @Test
    fun weChatClawBot_parseSendBodyAndChunkReplyTextPreserveEvidenceAndSurrogates() {
        val client = WeChatClawBotApiClient(mockk(relaxed = true))

        val invalid = client.parseSendBody("not-json", 200)
        assertFalse(invalid.ok)
        assertEquals("invalid_json", invalid.errorCode)
        assertEquals(DeliveryEvidence.Failed("invalid_json"), invalid.evidence)

        val revoked = client.parseSendBody("""{"status":"REVOKED"}""", 401)
        assertTrue(revoked.revoked)
        assertEquals("revoked", revoked.errorCode)
        assertEquals(DeliveryEvidence.Failed("revoked"), revoked.evidence)

        val err = client.parseSendBody("""{"errcode":4001}""", 200)
        assertFalse(err.ok)
        assertEquals("errcode_4001", err.errorCode)
        assertEquals(DeliveryEvidence.Failed("errcode_4001"), err.evidence)

        val ok = client.parseSendBody("""{"message_id":"msg_1"}""", 200)
        assertTrue(ok.ok)
        assertNull(ok.errorCode)
        assertEquals(DeliveryEvidence.Accepted, ok.evidence)

        // 3 chars + emoji(2 UTF-16 units) -> maxChars=4 不得在代理对中间切断
        val text = "abc\uD83D\uDE00xyz"
        val chunks = WeChatClawBotApiClient.chunkReplyText(text, maxChars = 4)
        assertEquals(text, chunks.joinToString(""))
        assertTrue(chunks.none { it.isNotEmpty() && Character.isHighSurrogate(it.last()) })
        assertTrue(chunks.none { it.isNotEmpty() && Character.isLowSurrogate(it.first()) })
    }
}
