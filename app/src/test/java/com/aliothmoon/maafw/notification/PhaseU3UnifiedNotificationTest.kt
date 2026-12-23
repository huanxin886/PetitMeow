package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.notification.provider.BarkProvider
import com.aliothmoon.maafw.notification.provider.CustomWebhookProvider
import com.aliothmoon.maafw.notification.provider.DeliveryAbortedByGuardException
import com.aliothmoon.maafw.notification.provider.DingTalkProvider
import com.aliothmoon.maafw.notification.provider.DiscordProvider
import com.aliothmoon.maafw.notification.provider.DiscordWebhookProvider
import com.aliothmoon.maafw.notification.provider.GotifyProvider
import com.aliothmoon.maafw.notification.provider.KookProvider
import com.aliothmoon.maafw.notification.provider.NotificationProvider
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.aliothmoon.maafw.notification.provider.QmsgProvider
import com.aliothmoon.maafw.notification.provider.QmsgV3Provider
import com.aliothmoon.maafw.notification.provider.QqBotProvider
import com.aliothmoon.maafw.notification.provider.ServerChanProvider
import com.aliothmoon.maafw.notification.provider.SmtpProvider
import com.aliothmoon.maafw.notification.provider.TelegramProvider
import com.aliothmoon.maafw.notification.provider.WeChatClawBotProvider
import com.aliothmoon.maafw.notification.qqbot.QqBotApiClient
import com.aliothmoon.maafw.notification.qqbot.QqBotSecretStore
import com.aliothmoon.maafw.notification.remote.wechat.WeChatClawBotApiClient
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSecretStore
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunEndReason
import com.aliothmoon.maafw.runner.TaskResult
import com.aliothmoon.maafw.security.CredentialCipher
import com.aliothmoon.maafw.security.CredentialCipherBackend
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.notification.ChannelSubscription
import io.github.huanxin886.petitmeow.core.notification.NotificationRateLimiter
import io.github.huanxin886.petitmeow.core.notification.NotificationSeverity
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplateConfig
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplatePreset
import io.github.huanxin886.petitmeow.core.notification.NotificationThrottleRule
import io.github.huanxin886.petitmeow.core.notification.QuietHoursPolicy
import io.github.huanxin886.petitmeow.core.notification.QuietPeriod
import io.github.huanxin886.petitmeow.core.notification.TaskDomainResolver
import io.github.huanxin886.petitmeow.core.notification.TaskDomains
import io.github.huanxin886.petitmeow.core.notification.TaskFilterMode
import io.github.huanxin886.petitmeow.core.notification.TaskFilterRule
import io.github.huanxin886.petitmeow.core.notification.TimingBottleneckItem
import io.github.huanxin886.petitmeow.core.notification.UnifiedNotificationPolicyConfig
import io.mockk.coEvery
import io.mockk.coVerify
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import io.mockk.verify
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
import kotlinx.coroutines.test.runTest
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.Protocol
import okhttp3.Request
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Before
import org.junit.Test
import java.time.ZoneId
import java.time.ZonedDateTime
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * Phase U3 端到端集成回归单测：
 * - 动态可重排 [NotificationScheduler] 调小间隔秒级唤醒与合并冲刷；
 * - [NotificationCenter] 统一任务白/黑名单（单任务与业务域）、跨午夜免打扰与 ERROR 穿透；
 * - `RUN_STARTED`、可选告警/时长上限外推、U2 Top-2 瓶颈摘要注入、有界 TTL 去重与高频璀璨鱼合并；
 * - [NotificationSettings] 旧配置平滑升级与 AES-256-GCM 密文字段无损兼容；
 * - [ExternalNotificationService] 单渠道订阅覆写（任务过滤/模板/单渠道最小间隔）；
 * - 全部 14 渠道 R1 `deliveryGuard` 零网络拦截与二次附图/降级重发前复核。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class PhaseU3UnifiedNotificationTest {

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

    private val shanghai = ZoneId.of("Asia/Shanghai")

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

    private fun jsonResponse(url: String, code: Int = 200, body: String): Response =
        Response.Builder()
            .request(Request.Builder().url(url).build())
            .protocol(Protocol.HTTP_1_1)
            .code(code)
            .message("mock")
            .body(body.toResponseBody("application/json".toMediaType()))
            .build()

    @Test
    fun scheduler_shrinkingIntervalMidRunWakesImmediatelyWithoutWaitingOldDelay() = runTest {
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                progressNotifyEnabled = "true",
                progressNotifyIntervalMinutes = "60",
            ),
        )
        val scheduler = NotificationScheduler(
            settingsFlow = settingsFlow,
            clock = { testScheduler.currentTime },
        )
        val revisions = NotificationPolicyRevisionStore()
        val firedAt = mutableListOf<Long>()

        val session = scheduler.start(
            scope = backgroundScope,
            executionId = "exec-1",
            startedAtMs = 0L,
            initialSettings = settingsFlow.value,
            policyRevisions = revisions,
            runnerPort = null,
            callbacks = NotificationScheduler.Callbacks(
                onProgressTick = { _, _ ->
                    val now = testScheduler.currentTime
                    firedAt += now
                    now
                },
                onWoodcuttingTick = { _, _ -> null },
                onBazaarTick = { _, _ -> null },
            ),
        )

        // 先推进 2 分钟：60 分钟间隔尚未到期，不应触发
        advanceTimeBy(120_000L)
        runCurrent()
        assertTrue("should not fire at 2m under 60m interval", firedAt.isEmpty())

        // 用户将间隔从 60 分钟调小为 1 分钟 -> 必须立刻唤醒并触发，无需干等剩余 58 分钟
        settingsFlow.value = settingsFlow.value.copy(progressNotifyIntervalMinutes = "1")
        runCurrent()
        assertEquals(listOf(120_000L), firedAt)

        // 再推进 1 分钟 -> 按新间隔再次触发
        advanceTimeBy(60_000L)
        runCurrent()
        assertEquals(listOf(120_000L, 180_000L), firedAt)

        session.cancel()
    }

    @Test
    fun scheduler_dynamicEnableMidRunAndCoalesceFlushWakeupWork() = runTest {
        val settingsFlow = MutableStateFlow(NotificationSettings())
        val scheduler = NotificationScheduler(
            settingsFlow = settingsFlow,
            clock = { testScheduler.currentTime },
        )
        val revisions = NotificationPolicyRevisionStore()
        val woodTicks = AtomicInteger(0)
        val coalesceFlushes = AtomicInteger(0)
        val nextFlushAt = AtomicLong(Long.MAX_VALUE)

        val session = scheduler.start(
            scope = backgroundScope,
            executionId = "exec-2",
            startedAtMs = 0L,
            initialSettings = settingsFlow.value,
            policyRevisions = revisions,
            runnerPort = null,
            callbacks = NotificationScheduler.Callbacks(
                onProgressTick = { _, _ -> null },
                onWoodcuttingTick = { _, _ ->
                    woodTicks.incrementAndGet()
                    testScheduler.currentTime
                },
                onBazaarTick = { _, _ -> null },
                nextCoalesceFlushAtMs = { nextFlushAt.get().takeIf { it != Long.MAX_VALUE } },
                onFlushCoalesced = {
                    coalesceFlushes.incrementAndGet()
                    nextFlushAt.set(Long.MAX_VALUE)
                },
            ),
        )

        advanceTimeBy(90_000L)
        runCurrent()
        assertEquals(0, woodTicks.get())
        assertEquals(0, coalesceFlushes.get())

        // 模拟高频事件入桶，10 秒后到期冲刷
        nextFlushAt.set(testScheduler.currentTime + 10_000L)
        session.wakeNow()
        advanceTimeBy(10_000L)
        runCurrent()
        assertEquals(1, coalesceFlushes.get())

        // 运行中动态开启伐木 1 分钟播报 -> 立即触发（已过 > 60s）
        settingsFlow.value = settingsFlow.value.copy(
            woodcuttingIntervalNotifyEnabled = "true",
            woodcuttingIntervalMinutes = "1",
        )
        runCurrent()
        assertEquals(1, woodTicks.get())

        session.cancel()
    }

    @Test
    fun notificationCenter_enforcesTaskFilterAndGlobalQuietHoursWithErrorBypass() = runTest {
        val quietMidnightMs = ZonedDateTime.of(2026, 12, 22, 1, 30, 0, 0, shanghai).toInstant().toEpochMilli()
        val daytimeMs = ZonedDateTime.of(2026, 12, 22, 10, 0, 0, 0, shanghai).toInstant().toEpochMilli()
        var nowMs = daytimeMs

        val baseSettings = NotificationSettings(
            enabledProviders = "ServerChan",
            serverChanSendKey = "SCT_1",
            sendOnComplete = "true",
            sendOnError = "true",
        )
        var settings = baseSettings.withUnifiedPolicy {
            it.copy(
                taskFilter = TaskFilterRule(
                    mode = TaskFilterMode.INCLUDE_ONLY,
                    taskIds = setOf("PetitCoastalFishing"),
                    domains = setOf(TaskDomains.WOODCUTTING),
                ),
                quietHours = QuietHoursPolicy(
                    enabled = true,
                    periods = listOf(QuietPeriod(23, 8)),
                    bypassSeverities = setOf(NotificationSeverity.ERROR),
                ),
            )
        }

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
            clock = { nowMs },
            zoneId = shanghai,
            timingBottlenecksProvider = {
                listOf(
                    TimingBottleneckItem("capture", "frame_grab", count = 50, exclMs = 200.0, avgMs = 4.0, p95Ms = 9.0),
                    TimingBottleneckItem("inference", "fish_det", count = 40, exclMs = 150.0, avgMs = 3.7, p95Ms = 7.2),
                    TimingBottleneckItem("ocr", "hud_ocr", count = 20, exclMs = 80.0, avgMs = 4.0, p95Ms = 6.0),
                )
            },
        )

        // 1. 白名单未命中（PetitClaimMail 属于 routine）-> 拦截
        center.onRunFinished(
            RunEndReason.Ran(ExecutionResult.Completed(listOf(TaskResult("PetitClaimMail", success = true)))),
        )
        assertEquals(0, provider.reports.size)

        // 2. 白名单按单任务 ID 命中（PetitCoastalFishing）-> 放行并注入 Top-2 耗时瓶颈摘要
        center.onRunFinished(
            RunEndReason.Ran(ExecutionResult.Completed(listOf(TaskResult("PetitCoastalFishing", success = true)))),
        )
        assertEquals(1, provider.reports.size)
        val summary = provider.reports.last().timingSummary
        assertNotNull(summary)
        assertTrue(summary!!.contains("frame_grab"))
        assertTrue(summary.contains("fish_det"))
        assertFalse("Top-2 summary must omit 3rd bottleneck", summary.contains("hud_ocr"))

        // 3. 白名单按业务域命中（woodcutting -> PetitAutoWoodcutting）-> 放行
        center.onRunFinished(
            RunEndReason.Ran(ExecutionResult.Completed(listOf(TaskResult("PetitAutoWoodcutting", success = true)))),
        )
        assertEquals(2, provider.reports.size)

        // 4. 跨午夜免打扰 01:30：普通 SUCCESS 静默，但 ERROR 穿透
        nowMs = quietMidnightMs
        center.onRunFinished(
            RunEndReason.Ran(ExecutionResult.Completed(listOf(TaskResult("PetitCoastalFishing", success = true)))),
        )
        assertEquals(2, provider.reports.size)

        center.onRunFinished(
            RunEndReason.Ran(
                ExecutionResult.Failed(
                    reason = uiTextFromFramework("network down"),
                    taskResults = listOf(TaskResult("PetitCoastalFishing", success = false)),
                ),
            ),
        )
        assertEquals(3, provider.reports.size)
        assertEquals(NotificationReportStatus.ERROR, provider.reports.last().status)

        // 5. 关闭 ERROR 穿透后，01:30 的 ERROR 也应被免打扰拦截
        settings = settings.withUnifiedPolicy {
            it.copy(quietHours = it.quietHours.copy(bypassSeverities = emptySet()))
        }
        center.onRunFinished(
            RunEndReason.Ran(
                ExecutionResult.Failed(
                    reason = uiTextFromFramework("network down 2"),
                    taskResults = listOf(TaskResult("PetitCoastalFishing", success = false)),
                ),
            ),
        )
        assertEquals(3, provider.reports.size)
    }

    @Test
    fun notificationCenter_supportsRunStartedExternalAlertsCoalescingAndBoundedTtlDedup() = runTest {
        var nowMs = 100_000L
        var settings = NotificationSettings(
            enabledProviders = "ServerChan",
            serverChanSendKey = "SCT_1",
            noCatchNotifyEnabled = "true",
            radiantCatchNotifyEnabled = "true",
        ).withUnifiedPolicy {
            it.copy(
                sendOnStart = true,
                externalAlertPushEnabled = true,
                externalTimeLimitPushEnabled = true,
                throttle = NotificationThrottleRule(
                    dedupTtlMs = 10_000L,
                    coalesceWindowMs = 60_000L,
                ),
            )
        }
        val settingsManager = mockk<NotificationSettingsManager>()
        coEvery { settingsManager.current() } answers { settings }
        val notifier = mockk<RunEventNotifier>(relaxed = true)
        val provider = CapturingProvider("ServerChan")
        val external = ExternalNotificationService(settingsManager, listOf(provider), this)
        val center = NotificationCenter(
            eventNotifier = notifier,
            external = external,
            settings = settingsManager,
            recorder = mockk(relaxed = true),
            renderText = ::renderStub,
            servicePort = FakePrivilegedServicePort(),
            clock = { nowMs },
            zoneId = shanghai,
        )
        val permit = center.createRunPermit("run-u3", startedAtMs = nowMs)
        val meta = RunNotificationMeta(
            executionId = "run-u3",
            startedAtMs = nowMs,
            profileName = "Daily",
            plannedTaskCount = 2,
            plannedTasks = listOf(TaskDomainResolver.taskRefOf("PetitCoastalFishing")),
        )

        // RUN_STARTED
        assertTrue(center.onRunStarted(permit, meta))
        assertEquals(NotificationReportStatus.RUN_STARTED, provider.reports.last().status)

        // 可选运行告警外推
        assertTrue(center.onRunAlertSuspend(uiTextFromFramework("watchdog warning"), permit, meta))
        assertEquals(NotificationReportStatus.RUN_ALERT, provider.reports.last().status)
        verify(exactly = 1) { notifier.notifyRunAlert(any(), any()) }

        // 可选时长上限外推
        center.onRunFinished(
            reason = RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())),
            stoppedAtLimit = true,
            permit = permit,
            runMeta = meta,
        )
        assertEquals(NotificationReportStatus.TIME_LIMIT, provider.reports.last().status)

        // 有界 TTL 去重：10s 内同 key 拦截，超过 10s 后自动过期可再次发送
        val noCatch = NotificationRuntimeEvent.NoCatchAlert(
            task = "PetitCoastalFishing",
            mode = "coastal",
            active = true,
            cycle = 0,
            elapsedSeconds = 300,
        )
        assertTrue(center.onNoCatchAlert(permit, meta, noCatch))
        assertFalse(center.onNoCatchAlert(permit, meta, noCatch))
        nowMs += 11_000L
        assertTrue(center.onNoCatchAlert(permit, meta, noCatch))

        // 高频璀璨鱼合并窗口（60s）：连出 3 条先入桶不立即外推，到期冲刷为 1 条合并摘要
        val beforeRadiant = provider.reports.size
        assertFalse(center.onRadiantCatch(permit, meta, NotificationRuntimeEvent.RadiantCatch("PetitCoastalFishing", "coastal", "FishA", 1)))
        nowMs += 5_000L
        assertFalse(center.onRadiantCatch(permit, meta, NotificationRuntimeEvent.RadiantCatch("PetitCoastalFishing", "coastal", "FishB", 2)))
        nowMs += 5_000L
        assertFalse(center.onRadiantCatch(permit, meta, NotificationRuntimeEvent.RadiantCatch("PetitCoastalFishing", "coastal", "FishC", 3)))
        assertEquals(beforeRadiant, provider.reports.size)
        assertNotNull(center.nextCoalesceFlushAtMs())

        nowMs += 60_000L
        assertEquals(1, center.flushCoalescedNotifications(permit, meta))
        assertEquals(beforeRadiant + 1, provider.reports.size)
        assertTrue(provider.reports.last().summary.contains("3"))

        // 域判定兼容权威 taskId 与旧中文兜底
        assertTrue(center.isWoodcuttingTask("PetitAutoWoodcutting"))
        assertTrue(center.isWoodcuttingTask("自动伐木"))
        assertFalse(center.isWoodcuttingTask("PetitCoastalFishing"))
        assertTrue(center.isBazaarBridgeFishingTask("PetitBazaarBridgeFishing"))
        assertTrue(center.isBazaarBridgeFishingTask("星海集市大桥"))
    }

    @Test
    fun settings_legacyUpgradeAndUnifiedPolicyRoundTripPreserveEncryptedSecrets() {
        val legacy = NotificationSettings(
            compactReport = "true",
            progressNotifyIntervalMinutes = "45",
            serverChanSendKey = "SCT_SECRET",
            telegramBotToken = "TG_TOKEN",
            unifiedPolicyJson = "",
        )
        val upgraded = legacy.resolvedUnifiedPolicy()
        assertEquals(NotificationTemplatePreset.COMPACT, upgraded.template.preset)
        assertEquals("PetitMeow", upgraded.template.effectiveBrand())
        assertEquals(45, upgraded.throttle.progressIntervalMin)
        assertFalse(upgraded.sendOnStart)
        assertFalse(upgraded.externalAlertPushEnabled)
        assertFalse(upgraded.externalTimeLimitPushEnabled)

        val updated = legacy.withUnifiedPolicy {
            it.copy(
                sendOnStart = true,
                taskFilter = TaskFilterRule(TaskFilterMode.EXCLUDE, setOf("PetitStartApp")),
                template = NotificationTemplateConfig(
                    preset = NotificationTemplatePreset.CUSTOM,
                    brand = "MeowBot",
                    customTitleTemplate = "[{brand}] {title}",
                    customBodyTemplate = "{summary}",
                ),
            )
        }
        val fakeCipher = CredentialCipher(
            object : CredentialCipherBackend {
                override fun encrypt(plaintext: String): String = "cipher:$plaintext"
                override fun decrypt(ciphertext: String): String = ciphertext.removePrefix("cipher:")
            },
        )

        val encrypted = NotificationSettingsManager.encryptSecrets(updated, fakeCipher)
        assertEquals("${CredentialCipher.PREFIX_V1}cipher:SCT_SECRET", encrypted.serverChanSendKey)
        assertEquals("${CredentialCipher.PREFIX_V1}cipher:TG_TOKEN", encrypted.telegramBotToken)

        val (decrypted, migrated) = NotificationSettingsManager.decryptSecrets(encrypted, fakeCipher)
        assertFalse(migrated)
        assertEquals("SCT_SECRET", decrypted.serverChanSendKey)
        assertEquals("TG_TOKEN", decrypted.telegramBotToken)
        val restored = decrypted.resolvedUnifiedPolicy()
        assertTrue(restored.sendOnStart)
        assertEquals("MeowBot", restored.template.effectiveBrand())
        assertEquals(NotificationTemplatePreset.CUSTOM, restored.template.preset)
        assertEquals(setOf("PetitStartApp"), restored.taskFilter.taskIds)
    }

    @Test
    fun externalService_honorsPerChannelTaskFilterTemplateOverrideAndChannelThrottle() = runTest {
        var nowMs = 50_000L
        val rateLimiter = NotificationRateLimiter(clock = { nowMs }, zoneId = { shanghai })
        val settings = NotificationSettings(
            enabledProviders = "ServerChan,Bark",
            serverChanSendKey = "SCT_1",
            barkSendKey = "BK_1",
        ).withUnifiedPolicy {
            it.copy(
                throttle = NotificationThrottleRule(channelMinIntervalMs = 60_000L),
                channelSubscriptions = mapOf(
                    "ServerChan" to ChannelSubscription(
                        channelId = "ServerChan",
                        taskFilterOverride = TaskFilterRule(
                            mode = TaskFilterMode.EXCLUDE,
                            domains = setOf(TaskDomains.FISHING),
                        ),
                    ),
                    "Bark" to ChannelSubscription(
                        channelId = "Bark",
                        templateId = "compact",
                    ),
                ),
            )
        }
        val settingsManager = mockk<NotificationSettingsManager>()
        coEvery { settingsManager.current() } returns settings
        val serverChan = CapturingProvider("ServerChan")
        val bark = CapturingProvider("Bark")
        val service = ExternalNotificationService(
            settingsManager = settingsManager,
            providerList = listOf(serverChan, bark),
            scope = this,
            rateLimiter = rateLimiter,
        )
        val permit = service.buildRunPermit("run-ch", settings, startedAtMs = nowMs)
        val fishingReport = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Done",
            summary = "Fishing done",
            taskRef = TaskDomainResolver.taskRefOf("PetitCoastalFishing"),
            timestampMs = nowMs,
        )

        service.dispatchReportNow(fishingReport, isTest = false, permit = permit)
        assertEquals("ServerChan excluded fishing domain", 0, serverChan.reports.size)
        assertEquals("Bark allowed fishing domain", 1, bark.reports.size)
        assertTrue("Bark template override applied compact", bark.reports.single().compact)

        // 10s 内再发 -> 命中单渠道 60s 最小间隔被节流
        nowMs += 10_000L
        service.dispatchReportNow(fishingReport.copy(timestampMs = nowMs), isTest = false, permit = permit)
        assertEquals(1, bark.reports.size)

        // 超过 60s 后放行
        nowMs += 60_000L
        service.dispatchReportNow(fishingReport.copy(timestampMs = nowMs), isTest = false, permit = permit)
        assertEquals(2, bark.reports.size)
    }

    @Test
    fun all14Providers_abortWithZeroNetworkCallsWhenDeliveryGuardDeniesChunk0() = runTest {
        val http = mockk<HttpClientHelper>(relaxed = true)
        val qqApi = mockk<QqBotApiClient>(relaxed = true)
        val qqSecrets = mockk<QqBotSecretStore> { every { readAppSecretOrNull() } returns "qq-secret" }
        val wxApi = mockk<WeChatClawBotApiClient>(relaxed = true)
        val wxSecrets = mockk<WeChatSecretStore> { every { readBotToken() } returns "wx-token" }
        val smtpCalls = AtomicInteger(0)
        val unusedManager = mockk<NotificationSettingsManager>()

        val fullSettings = NotificationSettings(
            serverChanSendKey = "SCT1",
            telegramBotToken = "tg-tok",
            telegramChatId = "123",
            discordBotToken = "dc-tok",
            discordUserId = "456",
            discordWebhookUrl = "https://discord.com/api/webhooks/1/a",
            dingTalkAccessToken = "dt-tok",
            kookBotToken = "kk-tok",
            kookTargetId = "ch-1",
            smtpServer = "smtp.example.com",
            smtpPort = "465",
            smtpUseSsl = "true",
            smtpFrom = "a@example.com",
            smtpTo = "b@example.com",
            barkServer = "https://api.day.app",
            barkSendKey = "bk-1",
            qmsgServer = "https://qmsg.example.com",
            qmsgKey = "qm-1",
            qmsgUser = "10001",
            qmsgV3Key = "q3-1",
            gotifyServer = "https://gotify.example.com",
            gotifyToken = "gt-1",
            customWebhookUrl = "https://hook.example.com/notify",
            qqBotAppId = "app-1",
            qqBotOwnerOpenId = "open-1",
            wechatApiBaseUrl = "https://wx.example.com",
            wechatOwnerUserId = "wx-user",
        )
        val allProviders: List<NotificationProvider> = listOf(
            ServerChanProvider(http, unusedManager),
            TelegramProvider(http, unusedManager),
            DiscordProvider(http, unusedManager),
            DiscordWebhookProvider(http, unusedManager),
            DingTalkProvider(http, unusedManager),
            KookProvider(http, unusedManager),
            SmtpProvider(unusedManager) { smtpCalls.incrementAndGet() },
            BarkProvider(http, unusedManager),
            QmsgProvider(http, unusedManager),
            QmsgV3Provider(http, unusedManager),
            GotifyProvider(http, unusedManager),
            CustomWebhookProvider(http, unusedManager),
            QqBotProvider(qqApi, unusedManager, qqSecrets),
            WeChatClawBotProvider(wxApi, unusedManager, wxSecrets),
        )
        assertEquals(14, allProviders.size)

        val denyAll = NotificationDeliveryGuard { false }
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Done",
            summary = "Body",
            timestampMs = 1_765_783_420_000L,
        )

        for (provider in allProviders) {
            try {
                provider.send(report, null, fullSettings, null, denyAll)
                fail("Expected DeliveryAbortedByGuardException for ${provider.id}")
            } catch (_: DeliveryAbortedByGuardException) {
                // expected
            }
        }
        assertEquals(0, smtpCalls.get())
        coVerify(exactly = 0) { http.post(any(), any(), any(), any()) }
        coVerify(exactly = 0) { http.postForm(any(), any(), any()) }
        coVerify(exactly = 0) { http.postMultipart(any(), any(), any()) }
        coVerify(exactly = 0) {
            qqApi.sendC2CMessage(any(), any(), any(), any(), any(), any(), any(), any(), any())
        }
        coVerify(exactly = 0) { wxApi.sendMessage(any(), any(), any(), any(), any()) }
    }

    @Test
    fun secondaryAttachmentAndFallbackPaths_recheckDeliveryGuardChunk1() = runTest {
        val http = mockk<HttpClientHelper>()
        coEvery { http.post(any(), any(), any(), any()) } answers {
            val url = firstArg<String>()
            when {
                url.endsWith("/users/@me/channels") -> jsonResponse(url, 200, """{"id":"dm-1"}""")
                url.contains("kookapp.cn") -> jsonResponse(url, 200, """{"code":0}""")
                else -> jsonResponse(url, 200, """{"ok":true}""")
            }
        }
        coEvery { http.postMultipart(any(), any(), any()) } answers {
            jsonResponse(firstArg(), 400, """{"message":"bad file"}""")
        }

        val unusedManager = mockk<NotificationSettingsManager>()
        val img = NotificationImage(byteArrayOf(1, 2, 3))
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Done",
            summary = "Body",
            timestampMs = 1_765_783_420_000L,
        )
        // 允许首包 chunk 0，但吊销二次附图/降级重试 chunk >= 1
        val revokeOnSecond = NotificationDeliveryGuard { chunk -> chunk == 0 }

        // 1. Telegram：正文成功发出后，chunk 1 被拒 -> 不调用 sendPhoto，首包返回成功并带证据
        val tgRes = TelegramProvider(http, unusedManager).send(
            report,
            img,
            NotificationSettings(telegramBotToken = "t", telegramChatId = "1"),
            canAttachImage = { true },
            deliveryGuard = revokeOnSecond,
        )
        assertEquals(NotificationSendResult.Success, tgRes)
        coVerify(exactly = 0) { http.postMultipart(match { it.contains("telegram.org") }, any(), any()) }

        // 2. KOOK：CardMessage 成功发出后，chunk 1 被拒 -> 不上传资产也不发 type=2
        val kookRes = KookProvider(http, unusedManager).send(
            report,
            img,
            NotificationSettings(kookBotToken = "k", kookTargetId = "c"),
            canAttachImage = { true },
            deliveryGuard = revokeOnSecond,
        )
        assertEquals(NotificationSendResult.Success, kookRes)
        coVerify(exactly = 0) { http.postMultipart(match { it.contains("kookapp.cn") }, any(), any()) }

        // 3. Discord Webhook：首包带图 400 失败，降级纯文本前 chunk 1 被拒 -> 抛出 DeliveryAbortedByGuardException 且不发纯文本回退
        try {
            DiscordWebhookProvider(http, unusedManager).send(
                report,
                img,
                NotificationSettings(discordWebhookUrl = "https://discord.com/api/webhooks/1/x"),
                deliveryGuard = revokeOnSecond,
            )
            fail("Expected DeliveryAbortedByGuardException before DiscordWebhook fallback")
        } catch (_: DeliveryAbortedByGuardException) {
            // expected
        }
        coVerify(exactly = 0) { http.post(match { it.contains("discord.com/api/webhooks") }, any(), any(), any()) }

        // 4. SMTP：首包带图失败，降级纯文本前 chunk 1 被拒 -> 抛出 DeliveryAbortedByGuardException 且只尝试 1 次
        val smtpAttempts = AtomicInteger(0)
        try {
            SmtpProvider(unusedManager) {
                smtpAttempts.incrementAndGet()
                throw jakarta.mail.MessagingException("attachment rejected")
            }.send(
                report,
                img,
                NotificationSettings(
                    smtpServer = "smtp.example.com",
                    smtpPort = "465",
                    smtpUseSsl = "true",
                    smtpFrom = "a@example.com",
                    smtpTo = "b@example.com",
                ),
                deliveryGuard = revokeOnSecond,
            )
            fail("Expected DeliveryAbortedByGuardException before SMTP text fallback")
        } catch (_: DeliveryAbortedByGuardException) {
            // expected
        }
        assertEquals(1, smtpAttempts.get())
    }
}
