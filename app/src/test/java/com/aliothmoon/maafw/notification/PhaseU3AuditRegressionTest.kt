package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.notification.provider.DiscordWebhookProvider
import com.aliothmoon.maafw.notification.provider.NotificationChannelFormatters
import com.aliothmoon.maafw.notification.provider.NotificationEmailFormatter
import com.aliothmoon.maafw.notification.provider.NotificationProvider
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.aliothmoon.maafw.notification.provider.NotificationWebhookFormatter
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.ui.notification.QuietPeriodsValidation
import com.aliothmoon.maafw.ui.notification.validateQuietPeriods
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.notification.ChannelSubscription
import io.github.huanxin886.petitmeow.core.notification.NotificationRateLimiter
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
import kotlinx.serialization.json.Json
import okhttp3.MediaType.Companion.toMediaType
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
import java.time.ZoneId
import java.time.ZonedDateTime
import java.util.concurrent.atomic.AtomicInteger

/**
 * Phase U3 双路盲审（#349）P1/P2/P3 缺陷收口回归单测：
 * - 单渠道 `templateId` 双向覆写（CUSTOM -> DEFAULT 清空、DEFAULT -> CUSTOM 保留 `{timing_summary}` 与时区）；
 * - `deliveryGuard` 拒收/发送失败不误锁单渠道长冷却；
 * - 合并桶按 `executionId` 分区与出桶二次复核（免打扰/过滤/璀璨开关）；
 * - `NotificationScheduler` 合并冲刷失败 2s 退避与 `cancelAndJoin()` 无忙等；
 * - Telegram HTML `CUSTOM` 实体安全截断（不切碎 `&lt;`/`&amp;` 且 `<b>...</b>` 完整闭合）；
 * - Email HTML 自定义模板渲染与 XSS 转义；
 * - `DiscordWebhookProvider` 429/5xx 返回 `Transient(Unknown)` 且不触发纯文本重复发包；
 * - `StarOrderReminderScheduler` 接入自定义模板/显式黑名单/不被 8 域白名单误杀；
 * - `validateQuietPeriods` 严格格式与段数校验 + Webhook `NaN/Infinity` 防护 + `unifiedPolicyJson` 单一权威源。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class PhaseU3AuditRegressionTest {

    private class CapturingProvider(
        override val id: String,
        private val resultSupplier: () -> NotificationSendResult = { NotificationSendResult.Success },
    ) : NotificationProvider {
        val reports = mutableListOf<NotificationReport>()
        override suspend fun send(title: String, content: String): NotificationSendResult = resultSupplier()

        override suspend fun send(
            report: NotificationReport,
            image: NotificationImage?,
            frozenSettings: NotificationSettings?,
            canAttachImage: (suspend () -> Boolean)?,
        ): NotificationSendResult {
            reports += report
            return resultSupplier()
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

    private fun jsonResponse(url: String, code: Int, body: String): Response =
        Response.Builder()
            .request(Request.Builder().url(url).build())
            .protocol(Protocol.HTTP_1_1)
            .code(code)
            .message("mock")
            .body(body.toResponseBody("application/json".toMediaType()))
            .build()

    @Test
    fun channelTemplateOverride_worksBidirectionallyAndPreservesTimingSummaryAndZone() = runTest {
        // 2026-12-22 14:30:00 Asia/Shanghai
        val ts = ZonedDateTime.of(2026, 12, 22, 14, 30, 0, 0, shanghai).toInstant().toEpochMilli()
        val bottlenecks = listOf(
            TimingBottleneckItem("capture", "frame_grab", count = 10, exclMs = 120.0, avgMs = 12.0, p95Ms = 24.0),
        )
        val settings = NotificationSettings(
            enabledProviders = "ServerChan,Bark",
            serverChanSendKey = "SCT1",
            barkSendKey = "BK1",
        ).withUnifiedPolicy {
            it.copy(
                template = NotificationTemplateConfig(
                    preset = NotificationTemplatePreset.CUSTOM,
                    brand = "Meow",
                    customTitleTemplate = "[{brand}] {time} {title}",
                    customBodyTemplate = "perf={timing_summary}",
                ),
                channelSubscriptions = mapOf(
                    "ServerChan" to ChannelSubscription("ServerChan", templateId = "default"),
                    "Bark" to ChannelSubscription("Bark", templateId = "custom"),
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
            zoneId = { shanghai },
        )

        // 场景 A：全局已预渲染 CUSTOM，单渠道覆写回 default 时必须清空 customRendered*
        val baseReport = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Done",
            summary = "Summary",
            timingSummary = TimingBottleneckItem.formatSummary(bottlenecks, limit = 2),
            timingBottlenecks = bottlenecks,
            timestampMs = ts,
        )
        val globalCustom = NotificationEventBridge.applyTemplate(
            report = baseReport,
            policy = settings.resolvedUnifiedPolicy(),
            timingBottlenecks = bottlenecks,
            zoneId = shanghai,
        )
        assertNotNull(globalCustom.customRenderedTitle)

        service.dispatchReportNow(globalCustom, isTest = false, permit = null)
        val scReport = serverChan.reports.single()
        assertNull("ServerChan override to default must clear customRenderedTitle", scReport.customRenderedTitle)
        assertNull("ServerChan override to default must clear customRenderedPlainBody", scReport.customRenderedPlainBody)
        assertNull("ServerChan override to default must clear customRenderedMarkdownBody", scReport.customRenderedMarkdownBody)

        // 场景 B：全局为 DEFAULT（未填 customRendered*），单渠道覆写为 custom 时必须保留 {timing_summary} 与上海时区 {time}
        val globalDefaultSettings = settings.withUnifiedPolicy {
            it.copy(template = it.template.copy(preset = NotificationTemplatePreset.DEFAULT))
        }
        coEvery { settingsManager.current() } returns globalDefaultSettings
        service.dispatchReportNow(baseReport, isTest = false, permit = null)
        val barkCustom = bark.reports.last()
        assertEquals("[Meow] 14:30:00 Done", barkCustom.customRenderedTitle)
        assertTrue(barkCustom.customRenderedPlainBody!!.contains("frame_grab"))
    }

    @Test
    fun channelThrottle_notConsumedWhenSendFailsOrGuardAborts() = runTest {
        var nowMs = 10_000L
        var shouldFail = true
        val limiter = NotificationRateLimiter(clock = { nowMs }, zoneId = { shanghai })
        val settings = NotificationSettings(
            enabledProviders = "ServerChan",
            serverChanSendKey = "SCT1",
        ).withUnifiedPolicy {
            it.copy(throttle = NotificationThrottleRule(channelMinIntervalMs = 60_000L))
        }
        val settingsManager = mockk<NotificationSettingsManager>()
        coEvery { settingsManager.current() } returns settings
        val provider = CapturingProvider("ServerChan") {
            if (shouldFail) {
                NotificationSendResult.Transient(uiTextFromFramework("temp"))
            } else {
                NotificationSendResult.Success
            }
        }
        val service = ExternalNotificationService(
            settingsManager = settingsManager,
            providerList = listOf(provider),
            scope = this,
            rateLimiter = limiter,
        )
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Done",
            summary = "Ok",
            timestampMs = nowMs,
        )

        // 首次瞬态失败不应锁死 60s 渠道冷却
        service.dispatchReportNow(report, isTest = false, permit = null)
        assertEquals(1, provider.reports.size)

        // 5s 后恢复正常，应立即放行并提交冷却
        shouldFail = false
        nowMs += 5_000L
        service.dispatchReportNow(report.copy(timestampMs = nowMs), isTest = false, permit = null)
        assertEquals(2, provider.reports.size)

        // 成功后的 5s 内应被渠道冷却节流
        nowMs += 5_000L
        service.dispatchReportNow(report.copy(timestampMs = nowMs), isTest = false, permit = null)
        assertEquals(2, provider.reports.size)
    }

    @Test
    fun coalescedFlush_isolatesExecutionIdAndRechecksPolicyAndToggleOnDrain() = runTest {
        var nowMs = ZonedDateTime.of(2026, 12, 22, 10, 0, 0, 0, shanghai).toInstant().toEpochMilli()
        var settings = NotificationSettings(
            enabledProviders = "ServerChan",
            serverChanSendKey = "SCT1",
            radiantCatchNotifyEnabled = "true",
        ).withUnifiedPolicy {
            it.copy(throttle = NotificationThrottleRule(coalesceWindowMs = 60_000L))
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
        )
        val permitA = center.createRunPermit("exec-A", startedAtMs = nowMs)
        val metaA = RunNotificationMeta("exec-A", startedAtMs = nowMs)
        val permitB = center.createRunPermit("exec-B", startedAtMs = nowMs)
        val metaB = RunNotificationMeta("exec-B", startedAtMs = nowMs)

        // 两轮各自入桶
        assertFalse(center.onRadiantCatch(permitA, metaA, NotificationRuntimeEvent.RadiantCatch("PetitCoastalFishing", "coastal", "FishA", 1)))
        assertFalse(center.onRadiantCatch(permitB, metaB, NotificationRuntimeEvent.RadiantCatch("PetitCoastalFishing", "coastal", "FishB", 1)))

        // 仅冲刷 exec-A，不影响 exec-B 桶
        assertEquals(1, center.flushCoalescedNotifications(permitA, metaA, forceAll = true, executionId = "exec-A"))
        assertEquals(1, provider.reports.size)
        assertNotNull("exec-B bucket must still be pending", center.nextCoalesceFlushAtMs("exec-B"))

        // 窗口期内用户关闭璀璨鱼开关 -> 出桶复核必须拦截 exec-B，绝不漏发
        settings = settings.copy(radiantCatchNotifyEnabled = "false")
        assertEquals(0, center.flushCoalescedNotifications(permitB, metaB, forceAll = true, executionId = "exec-B"))
        assertEquals(1, provider.reports.size)
    }

    @Test
    fun scheduler_backsOffWhenCoalesceFlushThrowsAndCancelsCleanly() = runTest {
        val settingsFlow = MutableStateFlow(NotificationSettings())
        val scheduler = NotificationScheduler(settingsFlow, clock = { testScheduler.currentTime })
        val attempts = AtomicInteger(0)

        val session = scheduler.start(
            scope = backgroundScope,
            executionId = "exec-backoff",
            startedAtMs = 0L,
            initialSettings = settingsFlow.value,
            policyRevisions = NotificationPolicyRevisionStore(),
            runnerPort = null,
            callbacks = NotificationScheduler.Callbacks(
                onProgressTick = { _, _ -> null },
                onWoodcuttingTick = { _, _ -> null },
                onBazaarTick = { _, _ -> null },
                // 持续返回已到期，模拟冲刷异常且未清空桶
                nextCoalesceFlushAtMs = { 0L },
                onFlushCoalesced = {
                    attempts.incrementAndGet()
                    throw IllegalStateException("simulated flush boom")
                },
            ),
        )

        // 推进 5 秒：2 秒退避下只应尝试 3 次左右，绝不 0ms CPU 死循环
        advanceTimeBy(5_000L)
        runCurrent()
        assertTrue("expected <= 4 attempts with 2s backoff, got ${attempts.get()}", attempts.get() in 2..4)
        session.cancelAndJoin()
    }

    @Test
    fun telegramHtmlCustomMode_truncatesSafelyWithoutSplittingEntitiesOrUnclosedBold() {
        val adversarialTitle = "<script>&".repeat(60)
        val adversarialBody = "<>&".repeat(2_000)
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Fallback",
            summary = "Fallback",
            customRenderedTitle = adversarialTitle,
            customRenderedPlainBody = adversarialBody,
            timestampMs = 1_765_783_420_000L,
        )

        val payload = NotificationChannelFormatters.formatTelegramHtml(report, shanghai)
        assertEquals("HTML", payload.parseMode)
        assertTrue("len=${payload.text.length}", payload.text.length <= 3_900)
        assertTrue(payload.text.startsWith("<b>"))
        assertTrue("closing </b> tag must remain intact", payload.text.contains("</b>"))
        // 检查所有 `&` 都属于合法完整实体（&amp; / &lt; / &gt;），绝无截断残片
        val invalidAmp = Regex("&(?!amp;|lt;|gt;)")
        assertFalse("found broken HTML entity in Telegram payload", invalidAmp.containsMatchIn(payload.text))
    }

    @Test
    fun emailFormatter_rendersCustomTemplateConsistentlyInHtmlAndPlainTextWithEscaping() {
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Original",
            summary = "Original summary",
            customRenderedTitle = "[Meow] <Custom> Title",
            customRenderedPlainBody = "Line1 <script>alert(1)</script>\nLine2 & ok",
            timestampMs = 1_765_783_420_000L,
        )

        val payload = NotificationEmailFormatter.format(report, hasInlineImage = true, zoneId = shanghai)
        assertEquals("[Meow] <Custom> Title", payload.subject)
        assertTrue(payload.plainText.contains("Line1 <script>alert(1)</script>"))
        assertFalse("HTML must escape script tag", payload.htmlBody.contains("<script>"))
        assertTrue(payload.htmlBody.contains("&lt;Custom&gt; Title"))
        assertTrue(payload.htmlBody.contains("Line1 &lt;script&gt;alert(1)&lt;/script&gt;<br/>Line2 &amp; ok"))
        assertTrue(payload.htmlBody.contains("cid:${NotificationEmailFormatter.INLINE_IMAGE_CID}"))
    }

    @Test
    fun discordWebhook_returnsTransientUnknownOn429And5xxWithoutDuplicateFallback() = runTest {
        val http = mockk<HttpClientHelper>()
        val img = NotificationImage(byteArrayOf(1, 2, 3))
        val settings = NotificationSettings(discordWebhookUrl = "https://discord.com/api/webhooks/1/tok")
        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Done",
            summary = "Body",
            timestampMs = 1_765_783_420_000L,
        )
        val provider = DiscordWebhookProvider(http, mockk())

        // 429 限流：必须返回 Transient(Unknown) 且绝不触发纯文本二次发包
        coEvery { http.postMultipart(any(), any(), any()) } answers {
            jsonResponse(firstArg(), 429, """{"message":"You are being rate limited","code":0}""")
        }
        val res429 = provider.send(report, img, settings)
        assertTrue(res429 is NotificationSendResult.Transient)
        assertEquals(DeliveryEvidence.Unknown, res429.toEvidence())
        coVerify(exactly = 0) { http.post(any(), any(), any(), any()) }

        // 503 服务端异常：同样返回 Transient(Unknown) 且不触发纯文本二次发包
        coEvery { http.postMultipart(any(), any(), any()) } answers {
            jsonResponse(firstArg(), 503, "Service Unavailable")
        }
        val res503 = provider.send(report, img, settings)
        assertTrue(res503 is NotificationSendResult.Transient)
        assertEquals(DeliveryEvidence.Unknown, res503.toEvidence())
        coVerify(exactly = 0) { http.post(any(), any(), any(), any()) }
    }

    @Test
    fun starOrderScheduler_appliesCustomTemplateHonorsBlacklistAndIgnoresTaskWhitelist() = runTest {
        val topOfHour = ZonedDateTime.of(2026, 12, 22, 10, 0, 5, 0, shanghai).toInstant().toEpochMilli()
        // 配置 8 域白名单仅选钓鱼 + CUSTOM 模板
        val settingsFlow = MutableStateFlow(
            NotificationSettings(
                starOrderReminderEnabled = "true",
                starOrderReminderMuted = "true",
                starOrderExternalNotifyEnabled = "true",
            ).withUnifiedPolicy {
                it.copy(
                    taskFilter = TaskFilterRule(
                        mode = TaskFilterMode.INCLUDE_ONLY,
                        domains = setOf(TaskDomains.FISHING),
                    ),
                    template = NotificationTemplateConfig(
                        preset = NotificationTemplatePreset.CUSTOM,
                        brand = "StarBot",
                        customTitleTemplate = "[{brand}] {date} {title}",
                        customBodyTemplate = "SO: {summary}",
                    ),
                )
            },
        )
        val settingsManager = mockk<NotificationSettingsManager>()
        every { settingsManager.settings } returns settingsFlow
        coEvery { settingsManager.current() } answers { settingsFlow.value }
        val external = mockk<ExternalNotificationService>(relaxed = true)

        val scheduler = StarOrderReminderScheduler(
            settingsManager = settingsManager,
            eventNotifier = mockk(relaxed = true),
            externalService = external,
            renderText = { "StarOrder" },
            appScope = backgroundScope,
            zoneId = { shanghai },
            playLocalChime = {},
        )

        // 1. INCLUDE_ONLY 钓鱼白名单不得误杀星订单提醒，且应用 CUSTOM 模板
        assertTrue(scheduler.checkAndFireIfDue(topOfHour))
        verify(exactly = 1) {
            external.sendReport(
                match {
                    it.customRenderedTitle == "[StarBot] 12-22 StarOrder" &&
                        it.customRenderedPlainBody == "SO: StarOrder"
                },
                isNull(),
                isNull(),
            )
        }

        // 2. 显式 EXCLUDE 排除 star_order 域时应抑制外部推送
        settingsFlow.value = settingsFlow.value.withUnifiedPolicy {
            it.copy(
                taskFilter = TaskFilterRule(
                    mode = TaskFilterMode.EXCLUDE,
                    domains = setOf(TaskDomains.STAR_ORDER),
                ),
            )
        }
        val nextHour = topOfHour + StarOrderReminderScheduler.HOUR_MS
        assertTrue(scheduler.checkAndFireIfDue(nextHour))
        verify(exactly = 1) { external.sendReport(any(), any(), any()) }
    }

    @Test
    fun quietPeriodValidator_webhookFiniteGuard_andAuthoritativeUnifiedPolicyJson() {
        // 1. 免打扰时段校验
        val valid = validateQuietPeriods("23-8, 12-14")
        assertTrue(valid is QuietPeriodsValidation.Valid)
        assertEquals("23-8,12-14", (valid as QuietPeriodsValidation.Valid).encoded)
        assertEquals(QuietPeriodsValidation.InvalidFormat, validateQuietPeriods(""))
        assertEquals(QuietPeriodsValidation.InvalidFormat, validateQuietPeriods("23-"))
        assertEquals(QuietPeriodsValidation.InvalidFormat, validateQuietPeriods("25-8"))
        assertEquals(QuietPeriodsValidation.InvalidFormat, validateQuietPeriods("23-8,"))
        assertEquals(
            QuietPeriodsValidation.TooManyPeriods(QuietPeriod.MAX_PERIODS),
            validateQuietPeriods("1-2,3-4,5-6,7-8,9-10"),
        )

        // 2. Webhook NaN/Infinity 防护
        val nanReport = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            datePrefix = "12-22",
            title = "Fish",
            summary = "Done",
            fishingSummary = NotificationReport.FishingSummary(
                sessions = 1,
                durationSecs = 0L,
                casts = 0,
                catches = 0,
                escaped = 0,
                timeouts = 0,
                eats = 0,
                catchesPerHour = Double.NaN,
                catchRatePct = Double.POSITIVE_INFINITY,
                goldCount = 0,
                purpleCount = 0,
                normalCount = 0,
                unknownCount = 0,
                goldShadowCount = 0,
                radiantCount = 0,
                newCount = 0,
            ),
            timestampMs = 1_765_783_420_000L,
        )
        val rendered = NotificationWebhookFormatter.renderCustomWebhookBody(
            template = """{"summary":{summary_json},"full":{report_json}}""",
            report = nanReport,
            zoneId = shanghai,
        )
        // 必须是严格合法 JSON（绝不含 NaN / Infinity）
        Json.parseToJsonElement(rendered)

        // 3. unifiedPolicyJson 非空时作为单一权威源，不被顶层默认值回退覆盖
        val persisted = NotificationSettings().withUnifiedPolicy {
            it.copy(
                sendOnStart = true,
                template = NotificationTemplateConfig(
                    preset = NotificationTemplatePreset.DEFAULT,
                    brand = "CustomBrand",
                ),
            )
        }
        val driftedMirror = persisted.copy(
            brandPrefix = "PetitMeow",
            sendOnStart = "false",
            compactReport = "true",
        )
        val resolved = driftedMirror.resolvedUnifiedPolicy()
        assertEquals("CustomBrand", resolved.template.effectiveBrand())
        assertTrue(resolved.sendOnStart)
        assertEquals(NotificationTemplatePreset.DEFAULT, resolved.template.preset)
    }
}
