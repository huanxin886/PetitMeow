package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.runner.FpsStats
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerState
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsAggregator
import com.aliothmoon.maafw.telemetry.RunDiagnosticReport
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.CurrentTaskProgress
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.QueueProgressSummary
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskInstanceSnapshot
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.time.ZoneId

/**
 * 覆盖 `/信息` 脱敏边界、`/状态` 强鉴权拒访、大厂 Markdown/纯文本双模态排版
 * （运行中、空闲态、不定进度严禁伪造百分比/假条、无样本严禁伪造 0.0 FPS）、事件去重与 bot 过滤。
 */
class QqBotCommandAndFormatterTest {

    private val credentials = QqBotCredentials("102010", "SUPER_SECRET_APP_KEY", "fp_cmd_1")
    private val fixedZone = ZoneId.of("Asia/Shanghai")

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
    fun infoCommandReturnsOnlySafeIdentityAndNeverLeaksSecretsOrRuntimeForUnauthorizedSender() = runTest {
        val harness = OfflineHttpHarness { call ->
            if (call.url.endsWith("/app/getAppAccessToken")) {
                200 to """{"access_token":"SECRET_LIVE_TOKEN_999","expires_in":7200}"""
            } else {
                200 to """{"id":"reply_info_1"}"""
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))
        val snapshotProvider = buildRunningSnapshotProvider()
        val handler = QqBotCommandHandler(
            apiClient = apiClient,
            statusSnapshotProvider = snapshotProvider,
            appVersion = "0.3.7-test",
            isGatewayOnline = { true },
            zoneId = fixedZone,
        )

        // 1. 陌生人发送 /信息（已绑定其他 OpenID）
        val settings = NotificationSettings(qqBotAppId = "102010", qqBotOwnerOpenId = "ADMIN_OPENID_XYZ")
        val outcome = handler.handleEvent(
            event = QqBotC2CMessageEvent(
                id = "msg_info_stranger",
                author = QqBotC2CAuthor(userOpenId = "STRANGER_OPENID_123"),
                content = "/\u4FE1\u606F",
            ),
            settings = settings,
            credentials = credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_INFO, outcome)
        val replyBody = harness.calls.last { it.url.contains("/messages") }.body
        assertTrue(replyBody.contains("STRANGER_OPENID_123"))
        assertTrue(replyBody.contains("0.3.7-test"))
        // 严禁泄露 Secret / Token / 管理员 OpenID / 正在运行的任务名
        assertFalse(replyBody.contains("SUPER_SECRET_APP_KEY"))
        assertFalse(replyBody.contains("SECRET_LIVE_TOKEN_999"))
        assertFalse(replyBody.contains("ADMIN_OPENID_XYZ"))
        assertFalse(replyBody.contains("CoastalFish"))
        assertFalse(replyBody.contains("Runtime Overview"))
    }

    @Test
    fun statusCommandEnforcesStrictOwnerAuthAndDeniesUnconfiguredOrUnauthorizedSenders() = runTest {
        val harness = OfflineHttpHarness { call ->
            if (call.url.endsWith("/app/getAppAccessToken")) {
                200 to """{"access_token":"tok_auth_check","expires_in":7200}"""
            } else {
                200 to """{"id":"reply_denied"}"""
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))
        val handler = QqBotCommandHandler(
            apiClient = apiClient,
            statusSnapshotProvider = buildRunningSnapshotProvider(),
            appVersion = "0.3.7-test",
            zoneId = fixedZone,
        )

        // 1. 未配置 ownerOpenId -> 拒绝并引导发送 /信息，零运行信息泄露
        val unconfiguredOutcome = handler.handleEvent(
            event = QqBotC2CMessageEvent(
                id = "msg_status_unconf",
                author = QqBotC2CAuthor(userOpenId = "ANY_USER"),
                content = "/\u72B6\u6001",
            ),
            settings = NotificationSettings(qqBotAppId = "102010", qqBotOwnerOpenId = ""),
            credentials = credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, unconfiguredOutcome)
        val unconfBody = harness.calls.last { it.url.contains("/messages") }.body
        assertTrue(unconfBody.contains("/info"))
        assertFalse(unconfBody.contains("CoastalFish"))
        assertFalse(unconfBody.contains("Display #4"))

        // 2. 非绑定者越权查询 /status -> 严格拒绝，零运行信息泄露
        val unauthOutcome = handler.handleEvent(
            event = QqBotC2CMessageEvent(
                id = "msg_status_unauth",
                author = QqBotC2CAuthor(userOpenId = "ATTACKER_OPENID"),
                content = "/status",
            ),
            settings = NotificationSettings(qqBotAppId = "102010", qqBotOwnerOpenId = "ADMIN_OPENID_XYZ"),
            credentials = credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, unauthOutcome)
        val unauthBody = harness.calls.last { it.url.contains("/messages") }.body
        assertTrue(unauthBody.contains("Access Denied"))
        assertFalse(unauthBody.contains("CoastalFish"))
        assertFalse(unauthBody.contains("Display #4"))
    }

    @Test
    fun statusCommandFormatsRunningAndIdleSnapshotsWithoutFabricatingIndeterminateProgressOrFps() = runTest {
        // 1. 运行中快照（带队列进度、BoundedWait 不定子进度、虚拟屏 FPS、今日渔获）
        val runningSnap = buildRunningSnapshotProvider().capture()
        val runningRendered = QqBotCommandFormatter.formatStatusReply(runningSnap, zoneId = fixedZone)

        assertTrue(runningRendered.markdown.contains("[███████░░░] 70%"))
        assertTrue(runningRendered.markdown.contains("**7 / 10**"))
        assertTrue(runningRendered.markdown.contains("CoastalFish"))
        assertTrue(runningRendered.markdown.contains("Display #4"))
        assertTrue(runningRendered.markdown.contains("29.8 FPS"))
        assertTrue(runningRendered.markdown.contains("Gold 4"))
        // BoundedWait 子进度行必须显示等待时长/上限（下划线按 QQ MD 规范安全转义），严禁伪造百分比
        val subLine = runningRendered.markdown.lineSequence().first { it.contains("Sub-progress") }
        assertTrue(subLine.contains("wait\\_hud"))
        assertTrue(runningRendered.plainText.contains("wait_hud"))
        assertFalse("BoundedWait must never fabricate percentage", subLine.contains("%"))
        // 严禁出现 GFM 表格与代码围栏
        assertFalse(runningRendered.markdown.contains("```"))
        assertFalse(runningRendered.markdown.contains("| --- |"))
        // 纯文本降级版同样包含核心指标且无 Markdown 语法
        assertTrue(runningRendered.plainText.contains("[███████░░░] 70%"))
        assertFalse(runningRendered.plainText.contains("## "))

        // 2. 不定队列（planned = 0）+ 无 FPS 样本 -> 严禁画假进度条或写 0.0 FPS
        val unplannedProvider = QqBotStatusSnapshotProvider(
            progressSnapshotProvider = {
                AuthoritativeRunSnapshot(
                    appSessionId = "s2",
                    executionId = "exec-unplanned",
                    sessionPhase = SessionLifecyclePhase.PREPARING,
                    queueSummary = QueueProgressSummary(planned = 0),
                    currentTaskProgress = CurrentTaskProgress.Unbounded(status = "probing", elapsedMs = 12_000L),
                )
            },
            runnerStateProvider = { RunnerState(phase = RunnerPhase.Preparing) },
            liveMetricsProvider = { LiveRunMetricsSnapshot.EMPTY },
            fishingLedgerProvider = { FishingStatsAggregator.aggregateSessions(emptyList()) },
            backendProvider = { RemoteBackend.ACCESSIBILITY },
            effectiveRunModeProvider = { RunMode.FOREGROUND },
            privilegedStateProvider = { PrivilegedServiceState.Disconnected },
        )
        val unplannedRendered = QqBotCommandFormatter.formatStatusReply(unplannedProvider.capture(), zoneId = fixedZone)
        assertFalse("Must not draw fake progress bar when planned=0", unplannedRendered.markdown.contains("█"))
        assertFalse("Must not draw fake progress bar when planned=0", unplannedRendered.markdown.contains("░"))
        assertFalse("Must not fabricate 0.0 FPS without samples", unplannedRendered.markdown.contains("0.0 FPS"))
        assertTrue(unplannedRendered.markdown.contains("No FPS samples yet"))
        assertTrue(unplannedRendered.markdown.contains("Foreground mode (no virtual display)"))

        // 3. 空闲态 -> 诚实汇报空闲并附最近一次诊断报告摘要
        val idleProvider = QqBotStatusSnapshotProvider(
            progressSnapshotProvider = { AuthoritativeRunSnapshot(appSessionId = "s3", sessionPhase = SessionLifecyclePhase.IDLE) },
            runnerStateProvider = { RunnerState(phase = RunnerPhase.Idle) },
            liveMetricsProvider = { LiveRunMetricsSnapshot.EMPTY },
            fishingLedgerProvider = { FishingStatsAggregator.aggregateSessions(emptyList()) },
            backendProvider = { RemoteBackend.SHIZUKU },
            effectiveRunModeProvider = { RunMode.BACKGROUND },
            privilegedStateProvider = { PrivilegedServiceState.Connected },
            latestDiagnosticReportProvider = {
                RunDiagnosticReport(
                    runId = "run_20261215_0830",
                    startedAtMs = 1_765_758_600_000L,
                    durationMs = 1_512_000L,
                    outcome = RunDiagnosticReport.OUTCOME_OK,
                    fpsAvg = 29.7,
                    tasks = listOf(
                        RunTaskDiagnostic(taskId = "StartGame", label = "StartGame", status = RunTaskDiagnostic.STATUS_OK),
                        RunTaskDiagnostic(taskId = "SignIn", label = "SignIn", status = RunTaskDiagnostic.STATUS_OK, retryCount = 1),
                    ),
                )
            },
        )
        val idleRendered = QqBotCommandFormatter.formatStatusReply(idleProvider.capture(), zoneId = fixedZone)
        assertTrue(idleRendered.markdown.contains("Idle"))
        assertTrue(idleRendered.markdown.contains("No task is currently running"))
        assertTrue(idleRendered.markdown.contains("Latest Run Summary"))
        assertTrue(idleRendered.markdown.contains("OK 2/2"))
        assertTrue(idleRendered.markdown.contains("29.7 FPS"))
    }

    @Test
    fun commandHandlerDeduplicatesWithin10MinutesAndIgnoresBots() = runTest {
        var nowMs = 10_000L
        val harness = OfflineHttpHarness { call ->
            if (call.url.endsWith("/app/getAppAccessToken")) {
                200 to """{"access_token":"tok_dedup","expires_in":7200}"""
            } else {
                200 to """{"id":"reply_ok"}"""
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))
        val handler = QqBotCommandHandler(
            apiClient = apiClient,
            statusSnapshotProvider = buildRunningSnapshotProvider(),
            appVersion = "0.3.7-test",
            deduplicator = C2CMessageDeduplicator(clock = { nowMs }),
            zoneId = fixedZone,
        )
        val settings = NotificationSettings(qqBotAppId = "102010", qqBotOwnerOpenId = "ADMIN_1")

        // 机器人自身消息直接忽略
        val botRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_bot", QqBotC2CAuthor(userOpenId = "ADMIN_1", bot = true), "/info"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.IGNORED_BOT, botRes)

        // 首次处理成功
        val first = handler.handleEvent(
            QqBotC2CMessageEvent("dup_msg_id", QqBotC2CAuthor(userOpenId = "ADMIN_1"), "/info"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_INFO, first)

        // 5 分钟内重复投递 -> 去重忽略
        nowMs += 5L * 60L * 1_000L
        val second = handler.handleEvent(
            QqBotC2CMessageEvent("dup_msg_id", QqBotC2CAuthor(userOpenId = "ADMIN_1"), "/info"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.IGNORED_DUPLICATE, second)
        assertEquals(1, harness.calls.count { it.url.contains("/messages") })

        // 超过 10 分钟 TTL -> 重新放行
        nowMs += 6L * 60L * 1_000L
        val third = handler.handleEvent(
            QqBotC2CMessageEvent("dup_msg_id", QqBotC2CAuthor(userOpenId = "ADMIN_1"), "/info"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_INFO, third)
        assertEquals(2, harness.calls.count { it.url.contains("/messages") })
    }

    private fun buildRunningSnapshotProvider(): QqBotStatusSnapshotProvider {
        val nowMs = 1_765_786_000_000L
        val fishingSession = FishingSessionRecord(
            sessionId = "fs-1",
            dayKey = com.aliothmoon.maafw.stats.serverGameDayKey(nowMs, fixedZone),
            mode = "coastal",
            startedAtMs = nowMs - 1_200_000L,
            updatedAtMs = nowMs,
            durationSecs = 1_200L,
            casts = 62,
            catches = 48,
            goldRarityCatches = 4,
            purpleRarityCatches = 11,
            normalRarityCatches = 33,
            radiantCatches = 2,
        )
        val ledger = FishingStatsAggregator.aggregateSessions(listOf(fishingSession))
        return QqBotStatusSnapshotProvider(
            progressSnapshotProvider = {
                AuthoritativeRunSnapshot(
                    appSessionId = "s-run",
                    executionId = "exec-1",
                    sessionPhase = SessionLifecyclePhase.RUNNING,
                    sessionOutcome = SessionOutcome.PENDING,
                    startedAtEpochMs = nowMs - 755_000L,
                    queueSummary = QueueProgressSummary(
                        planned = 10,
                        started = 8,
                        succeeded = 6,
                        failed = 0,
                        skipped = 1,
                        currentTaskOneBasedIndex = 8,
                        currentTaskName = "CoastalFish",
                        currentTaskLabel = "CoastalFish",
                        currentTaskAttempt = 2,
                    ),
                    tasks = listOf(
                        TaskInstanceSnapshot("t1", 1, "StartGame", "StartGame", TaskLifecycleStatus.SUCCEEDED, 1, 0, durationMs = 28_000L),
                        TaskInstanceSnapshot("t8", 8, "CoastalFish", "CoastalFish", TaskLifecycleStatus.RUNNING, 2, 1),
                    ),
                    currentTaskProgress = CurrentTaskProgress.BoundedWait(
                        stage = "wait_hud",
                        waitedMs = 15_000L,
                        timeoutMs = 300_000L,
                    ),
                    displaySummary = DisplaySnapshotSummary(
                        displayId = 4,
                        actualSize = "1280x720",
                        frameAgeMs = 18L,
                        readyForBusinessInput = true,
                    ),
                )
            },
            runnerStateProvider = { RunnerState(phase = RunnerPhase.Running) },
            liveMetricsProvider = {
                LiveRunMetricsSnapshot(
                    runId = "exec-1",
                    fps = FpsStats(current = 29.8, avg = 29.5, p50 = 29.6, p95 = 30.0, sampleCount = 60),
                    stepCount = 42,
                )
            },
            fishingLedgerProvider = { ledger },
            backendProvider = { RemoteBackend.SHIZUKU },
            effectiveRunModeProvider = { RunMode.BACKGROUND },
            privilegedStateProvider = { PrivilegedServiceState.Connected },
            activeProfileNameProvider = { "DailyProfile" },
            clock = { nowMs },
            zoneId = fixedZone,
        )
    }
}
