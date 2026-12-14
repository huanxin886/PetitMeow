package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.provider.NotificationProvider
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import com.aliothmoon.maafw.privileged.FakePrivilegedService
import com.aliothmoon.maafw.privileged.FakePrivilegedServicePort
import com.aliothmoon.maafw.runner.ActiveExecution
import com.aliothmoon.maafw.runner.CompletionScreenshotHook
import com.aliothmoon.maafw.runner.DiscardingRunJournal
import com.aliothmoon.maafw.runner.EngageResult
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.NotificationHook
import com.aliothmoon.maafw.runner.RunContext
import com.aliothmoon.maafw.runner.RunEndReason
import com.aliothmoon.maafw.runner.RunLogRecorder
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunTrigger
import com.aliothmoon.maafw.runner.TaskResult
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import io.mockk.verify
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import com.aliothmoon.maafw.di.buildNotificationProfitEstimate
import com.aliothmoon.maafw.stats.FishProfitEstimator
import java.io.File
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 覆盖 Astra 05-05 原子许可交集校验、运行时改配置拦截、二次发图撤销、
 * 手动停止推送、长挂机周期进度节流、暂停自动推送与钓鱼小结采集。
 */
class NotificationPermitAndLifecycleTest {

    private class RecordingProvider(
        override val id: String,
        override val supportsImage: Boolean = false,
    ) : NotificationProvider {
        val calls = mutableListOf<RecordedCall>()

        data class RecordedCall(
            val report: NotificationReport,
            val image: NotificationImage?,
            val frozenSettings: NotificationSettings?,
            val imageGuardResult: Boolean?,
        )

        override suspend fun send(title: String, content: String): NotificationSendResult =
            NotificationSendResult.Success

        override suspend fun send(
            report: NotificationReport,
            image: NotificationImage?,
            frozenSettings: NotificationSettings?,
            canAttachImage: (suspend () -> Boolean)?,
        ): NotificationSendResult {
            val guard = canAttachImage?.invoke()
            calls += RecordedCall(report, image, frozenSettings, guard)
            return NotificationSendResult.Success
        }
    }

    private val plan = RunPlan(
        projectName = "PetitMeow",
        projectVersion = "1",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("官服", listOf("./base")),
        runConfigurationId = RunConfigurationId("c1"),
        tasks = emptyList(),
    )

    @Before
    fun setUp() {
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
    }

    @After
    fun tearDown() {
        unmockkObject(MaaDispatchers)
    }

    @Test
    fun permitEnforcesStartIntersectCurrentAndNeverLeaksSecretsInToString() = runTest {
        val tg = RecordingProvider("Telegram", supportsImage = true)
        val bark = RecordingProvider("Bark", supportsImage = false)
        val gotify = RecordingProvider("Gotify", supportsImage = false)

        val startSettings = NotificationSettings(
            enabledProviders = "Telegram,Bark",
            attachScreenshot = "true",
            sendOnComplete = "true",
            telegramBotToken = "SECRET_BOT_TOKEN_1",
            telegramChatId = "chat-1",
            barkSendKey = "SECRET_BARK_KEY_1",
            gotifyServer = "https://gotify.local",
            gotifyToken = "SECRET_GOTIFY_1",
        )
        var currentSettings = startSettings
        val settingsManager = mockk<NotificationSettingsManager> {
            coEvery { current() } answers { currentSettings }
        }
        val service = ExternalNotificationService(settingsManager, listOf(tg, bark, gotify), backgroundScope)
        val permit = service.buildRunPermit("run-1", startSettings, startedAtMs = 1_000L)

        // 绝不在日志字符串里暴露明文凭据
        val permitStr = permit.toString() + permit.initialRecipients.values.joinToString()
        assertFalse(permitStr.contains("SECRET_BOT_TOKEN_1"))
        assertFalse(permitStr.contains("SECRET_BARK_KEY_1"))
        assertFalse(permitStr.contains("chat-1"))

        // 运行期间：
        // 1. 新增启用 Gotify（启动时未启用）-> 必须被拦截；
        // 2. 修改 Telegram chatId（收件人变更）-> 指纹不一致，必须被拦截；
        // 3. Bark 配置未变且仍启用 -> 必须放行，且透传启动冻结快照 startSettings！
        currentSettings = startSettings.copy(
            enabledProviders = "Telegram,Bark,Gotify",
            telegramChatId = "chat-2-attacker",
        )

        val report = NotificationReport(
            status = NotificationReportStatus.SUCCESS,
            title = "Done",
            summary = "All done",
        )
        service.dispatchReportNow(report, isTest = false, image = NotificationImage(byteArrayOf(7)), permit = permit)

        assertEquals(0, tg.calls.size)
        assertEquals(0, gotify.calls.size)
        assertEquals(1, bark.calls.size)
        assertEquals(startSettings, bark.calls.single().frozenSettings)
    }

    @Test
    fun pausedAutoProviderSkipsAutoPushButAllowsManualTestPush() = runTest {
        val bark = RecordingProvider("Bark")
        val gotify = RecordingProvider("Gotify")
        val settings = NotificationSettings(
            enabledProviders = "Bark,Gotify",
            pausedAutoProviders = "Bark",
            barkSendKey = "bk",
            gotifyServer = "https://g.local",
            gotifyToken = "gt",
        )
        val settingsManager = mockk<NotificationSettingsManager> { coEvery { current() } returns settings }
        val service = ExternalNotificationService(settingsManager, listOf(bark, gotify), backgroundScope)
        val report = NotificationReport(status = NotificationReportStatus.SUCCESS, title = "Done", summary = "ok")

        // 自动推送：Bark 被暂停，只发 Gotify
        val permit = service.buildRunPermit("run-2", settings)
        service.dispatchReportNow(report, isTest = false, permit = permit)
        assertEquals(0, bark.calls.size)
        assertEquals(1, gotify.calls.size)

        // 手动测试推送：Bark 与 Gotify 均发送
        service.dispatchReportNow(report.copy(status = NotificationReportStatus.TEST), isTest = true)
        assertEquals(1, bark.calls.size)
        assertEquals(2, gotify.calls.size)
    }

    @Test
    fun completionScreenshotHookSkipsCaptureWhenPermissionRevokedMidRun() = runTest {
        val tg = RecordingProvider("Telegram", supportsImage = true)
        val startSettings = NotificationSettings(
            enabledProviders = "Telegram",
            attachScreenshot = "true",
            sendOnComplete = "true",
            telegramBotToken = "tok",
            telegramChatId = "chat-a",
        )
        var liveSettings = startSettings
        val settingsManager = mockk<NotificationSettingsManager> { coEvery { current() } answers { liveSettings } }
        val external = ExternalNotificationService(settingsManager, listOf(tg), backgroundScope)
        val center = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = external,
            settings = settingsManager,
            recorder = mockk(relaxed = true),
            renderText = UiText::toString,
            servicePort = FakePrivilegedServicePort(),
        )
        val fakeService = FakePrivilegedService().apply { frameJpeg = byteArrayOf(5, 6, 7) }
        val notifyHook = NotificationHook(center)
        val shotHook = CompletionScreenshotHook(center, FakePrivilegedServicePort(fakeService))

        // 场景 1：运行中途关闭 attachScreenshot -> 收尾跳过抓图，endScreenshot 为 null
        val ctxRevoked = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, plan, journal = DiscardingRunJournal)
        notifyHook.engage(ctxRevoked)
        val engagedRevoked = shotHook.engage(ctxRevoked) as EngageResult.Engaged
        liveSettings = startSettings.copy(attachScreenshot = "false")
        engagedRevoked.release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertNull(ctxRevoked.endScreenshot.get())

        // 场景 2：运行中途修改 Telegram 收件人 -> 指纹变化，同样跳过抓图
        liveSettings = startSettings
        val ctxSwitched = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, plan, journal = DiscardingRunJournal)
        notifyHook.engage(ctxSwitched)
        val engagedSwitched = shotHook.engage(ctxSwitched) as EngageResult.Engaged
        liveSettings = startSettings.copy(telegramChatId = "chat-b")
        engagedSwitched.release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertNull(ctxSwitched.endScreenshot.get())

        // 场景 3：配置不变 -> 正常抓取结束截图
        liveSettings = startSettings
        val ctxOk = RunContext(RunTrigger.Manual, RunMode.BACKGROUND, plan, journal = DiscardingRunJournal)
        notifyHook.engage(ctxOk)
        val engagedOk = shotHook.engage(ctxOk) as EngageResult.Engaged
        engagedOk.release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertArrayEquals(byteArrayOf(5, 6, 7), ctxOk.endScreenshot.get())
    }

    @Test
    fun manualStopPushesStructuredReportOnlyWhenSendOnManualStopEnabled() = runTest {
        val ext = mockk<ExternalNotificationService>(relaxed = true)
        var currentSettings = NotificationSettings(sendOnManualStop = "true", includeFishingSummary = "true")
        val settingsMgr = mockk<NotificationSettingsManager> { coEvery { current() } answers { currentSettings } }
        val fishing = NotificationReport.FishingSummary(catches = 12, casts = 15, durationSecs = 600L)
        val center = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = ext,
            settings = settingsMgr,
            recorder = mockk(relaxed = true),
            renderText = UiText::toString,
            servicePort = FakePrivilegedServicePort(),
            fishingSummaryProvider = { _, _ -> fishing },
            clock = { 1_765_783_420_000L },
        )

        val meta = RunNotificationMeta(executionId = "e1", startedAtMs = 1_765_782_820_000L, profileName = "Daily", plannedTaskCount = 2)
        center.onRunFinished(
            reason = RunEndReason.Ran(ExecutionResult.Cancelled(listOf(TaskResult("t1", success = true)))),
            stoppedAtLimit = false,
            runMeta = meta,
        )

        verify(exactly = 1) {
            ext.sendReport(
                match {
                    it.status == NotificationReportStatus.MANUAL_STOP &&
                        it.fishingSummary?.catches == 12 &&
                        it.tasks?.succeeded == 1
                },
                null,
                null,
            )
        }

        // 关闭开关后不再推送
        currentSettings = NotificationSettings(sendOnManualStop = "false")
        center.onRunFinished(RunEndReason.Ran(ExecutionResult.Cancelled(emptyList())), stoppedAtLimit = false, runMeta = meta)
        verify(exactly = 1) { ext.sendReport(any(), any(), any()) }
    }

    @Test
    fun progressTickThrottlesByIntervalRespectsToggleAndIncludesUnavailableHint() = runTest {
        val bark = RecordingProvider("Bark")
        var currentSettings = NotificationSettings(
            enabledProviders = "Bark",
            barkSendKey = "bk",
            progressNotifyEnabled = "true",
            progressNotifyIntervalMinutes = "30",
            includeFishingSummary = "true",
            includeLogDetails = "true",
        )
        val settingsMgr = mockk<NotificationSettingsManager> { coEvery { current() } answers { currentSettings } }
        val external = ExternalNotificationService(settingsMgr, listOf(bark), backgroundScope)
        val mockExternal = mockk<ExternalNotificationService>(relaxed = true)
        var nowMs = 100_000L
        var fishStats: NotificationReport.FishingSummary? = null

        val center = NotificationCenter(
            eventNotifier = mockk(relaxed = true),
            external = mockExternal,
            settings = settingsMgr,
            recorder = mockk(relaxed = true),
            renderText = UiText::toString,
            servicePort = FakePrivilegedServicePort(),
            fishingSummaryProvider = { _, _ -> fishStats },
            clock = { nowMs },
        )
        val permit = external.buildRunPermit("run-p", currentSettings, startedAtMs = 100_000L)
        val meta = RunNotificationMeta("run-p", startedAtMs = 100_000L, profileName = "Coastal", plannedTaskCount = 2)
        val active = ActiveExecution(
            executionId = "run-p",
            runConfigurationId = RunConfigurationId("c1"),
            currentTaskName = "CoastalFish",
            completedTaskCount = 1,
            totalTaskCount = 2,
            taskResults = listOf(TaskResult("StartApp", success = true)),
            taskLabels = mapOf("CoastalFish" to "巡海钓鱼"),
        )

        // 10 分钟后未满 30 分钟 -> 节流跳过
        nowMs = 100_000L + 10 * 60_000L
        assertNull(center.onProgressTick(permit, meta, active, lastSentAtMs = 100_000L))
        verify(exactly = 0) { mockExternal.sendReport(any(), any(), any()) }

        // 30 分钟整且尚无钓鱼数据 -> 发送 PROGRESS 报告并携带缺统计提示，且不含日志尾部
        nowMs = 100_000L + 30 * 60_000L
        val firstSent = center.onProgressTick(permit, meta, active, lastSentAtMs = 100_000L)
        assertEquals(nowMs, firstSent)
        verify(exactly = 1) {
            mockExternal.sendReport(
                match {
                    it.status == NotificationReportStatus.PROGRESS &&
                        it.fishingSummary == null &&
                        !it.alertDetail.isNullOrBlank() &&
                        it.logTail.isEmpty()
                },
                null,
                permit,
            )
        }

        // 60 分钟整且已有钓鱼统计 -> 携带钓鱼小结且不再带缺统计提示
        nowMs = 100_000L + 60 * 60_000L
        fishStats = NotificationReport.FishingSummary(catches = 42, casts = 45, durationSecs = 3500L)
        val secondSent = center.onProgressTick(permit, meta, active, lastSentAtMs = firstSent!!)
        assertEquals(nowMs, secondSent)
        verify(exactly = 1) {
            mockExternal.sendReport(
                match {
                    it.status == NotificationReportStatus.PROGRESS &&
                        it.fishingSummary?.catches == 42 &&
                        it.alertDetail == null
                },
                null,
                permit,
            )
        }

        // 运行期间关闭 progressNotifyEnabled -> 立即停止发送
        currentSettings = currentSettings.copy(progressNotifyEnabled = "false")
        nowMs = 100_000L + 95 * 60_000L
        assertNull(center.onProgressTick(permit, meta, active, lastSentAtMs = secondSent!!))
    }

    @Test
    fun fishingReportSummaryCollectorExtractsSixItemsWithinRunWindow() {
        val oldSession = FishingSessionRecord(
            sessionId = "s-old",
            dayKey = "2025-12-14",
            mode = "coastal",
            startedAtMs = 1_000L,
            updatedAtMs = 5_000L,
            endedAtMs = 5_000L,
            durationSecs = 100L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            casts = 10,
            catches = 9,
        )
        val activeRunSession = FishingSessionRecord(
            sessionId = "s-run",
            dayKey = "2025-12-15",
            mode = "coastal",
            startedAtMs = 100_000L,
            updatedAtMs = 700_000L,
            endedAtMs = 700_000L,
            durationSecs = 600L,
            status = FishingSessionRecord.STATUS_INTERRUPTED,
            interruptReason = FishingSessionRecord.REASON_NO_CATCH_TIMEOUT,
            casts = 20,
            catches = 18,
            goldRarityCatches = 2,
            purpleRarityCatches = 4,
            normalRarityCatches = 12,
            radiantCatches = 1,
            escaped = 1,
            timeouts = 1,
            fishCounts = mapOf("黄金突额隆头鱼" to 2, "草鱼" to 16),
            radiantFishCounts = mapOf("黄金突额隆头鱼" to 1),
        )
        val snapshot = FishingStatsAggregator.aggregateSessions(listOf(oldSession, activeRunSession))

        val collected = FishingReportSummaryCollector.collect(
            snapshot = snapshot,
            runStartMs = 99_000L,
            runEndMs = 705_000L,
            renderText = UiText::toString,
            profitEstimator = {
                NotificationReport.ProfitEstimate(
                    directWeightedCoins = 800L,
                    soupStrategyWeightedCoins = 960L,
                    soupPotCount = 8,
                )
            },
        )

        assertNotNull(collected)
        assertEquals(1, collected!!.sessions)
        assertEquals(18, collected.catches)
        assertEquals(20, collected.casts)
        assertEquals(1, collected.radiantCount)
        assertEquals(1, collected.rareSpecies.size)
        assertEquals("黄金突额隆头鱼", collected.rareSpecies.single().name)
        assertEquals(800L, collected.profitEstimate?.directWeightedCoins)
        assertNotNull(collected.stopOrInterruptReason)
    }

    @Test
    fun fishingReportSummaryCollectorIntegratesRealFishProfitAsset() {
        val assetFile = listOf(
            File("src/main/assets/data/fish_prices.json"),
            File("app/src/main/assets/data/fish_prices.json"),
        ).first(File::isFile)
        val estimator = FishProfitEstimator.fromFile(assetFile)
        assertTrue(estimator.catalogSize >= 139)

        val session = FishingSessionRecord(
            sessionId = "s-profit",
            dayKey = "2026-12-15",
            mode = "coastal",
            startedAtMs = 200_000L,
            updatedAtMs = 500_000L,
            endedAtMs = 500_000L,
            durationSecs = 300L,
            status = FishingSessionRecord.STATUS_COMPLETED,
            casts = 6,
            catches = 6,
            goldRarityCatches = 1,
            normalRarityCatches = 5,
            radiantCatches = 1,
            fishCounts = mapOf("黄金突额隆头鱼" to 1, "草鱼" to 4, "潜水艇河鲀" to 1),
            radiantFishCounts = mapOf("黄金突额隆头鱼" to 1),
        )
        val snapshot = FishingStatsAggregator.aggregateSessions(listOf(session))

        val collected = FishingReportSummaryCollector.collect(
            snapshot = snapshot,
            runStartMs = 199_000L,
            runEndMs = 505_000L,
            renderText = { "estimate-only" },
            profitEstimator = { matched ->
                buildNotificationProfitEstimate(matched, estimator) { "estimate-only" }
            },
        )

        assertNotNull(collected?.profitEstimate)
        val profit = collected!!.profitEstimate!!
        assertTrue(profit.directWeightedCoins > 0L)
        assertTrue((profit.soupStrategyWeightedCoins ?: 0L) >= profit.directWeightedCoins)
        assertEquals(2, profit.soupPotCount)
        assertEquals(1, profit.unpricedCount)
        assertEquals(1, profit.excludedRadiantCount)
        assertEquals("estimate-only", profit.disclaimer)
    }
}
