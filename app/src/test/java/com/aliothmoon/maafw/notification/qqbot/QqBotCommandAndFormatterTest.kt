package com.aliothmoon.maafw.notification.qqbot

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.bot.BotControlResult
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
import kotlinx.serialization.json.JsonObject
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

    @Test
    fun menuStartStopFishingCommandsAndAliasesWorkForBoundOwner() = runTest {
        val harness = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") ->
                    200 to """{"access_token":"tok_full","expires_in":7200}"""

                call.url.contains("/v2/users/") && call.url.endsWith("/messages") ->
                    200 to """{"id":"ok_cmd"}"""

                else -> 404 to "{}"
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))
        val fakeControl = FakeRemoteControlPort(
            profiles = listOf(
                QqBotProfileItem(1, "p1", "Coastal Fishing", isSelected = true, isRunning = true),
                QqBotProfileItem(2, "p2", "Fixed Spot", isSelected = false, isRunning = false),
                QqBotProfileItem(3, "p3", "Auto Cooking", isSelected = false, isRunning = false),
            ),
            running = true,
        )
        val handler = QqBotCommandHandler(
            apiClient = apiClient,
            statusSnapshotProvider = buildRichFishingSnapshotProvider(),
            appVersion = "0.3.7-test",
            zoneId = fixedZone,
            remoteControlPort = fakeControl,
        )
        val settings = NotificationSettings(qqBotAppId = "102010", qqBotOwnerOpenId = "OWNER_OK")

        // 1. /菜单（含全角空格与大写别名）
        val menuRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_menu_1", QqBotC2CAuthor(userOpenId = "OWNER_OK"), " \u3000/\u83DC\u5355 "),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_MENU, menuRes)
        val menuPayload = qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject
        assertTrue("Menu should include inline keyboard", menuPayload.containsKey("keyboard"))
        val menuMd = menuPayload["markdown"]!!.jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(menuMd.contains("Coastal Fishing"))
        assertTrue(menuMd.contains("[Running]"))
        assertTrue(menuMd.contains("[Idle]"))

        // 2. /开始自动流 非数字参数 -> 拒绝且绝不调用 startProfile
        val invalidArgRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_start_bad", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/\u5F00\u59CB\u81EA\u52A8\u6D41\u3000abc"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_START, invalidArgRes)
        assertEquals(0, fakeControl.startCalls.size)

        // 3. /开始自动流 2（当前运行中）-> 防重入不覆盖
        val busyStartRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_start_busy", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/START 2"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_START, busyStartRes)
        assertEquals(listOf(2), fakeControl.startCalls)
        val busyMd = (qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject)["markdown"]!!
            .jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(busyMd.contains("/stop"))

        // 4. /停止自动流（运行中 -> 停止，空闲 -> 礼貌提示）
        val stopRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_stop_1", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/\u505C\u6B62\u81EA\u52A8\u6D41"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_STOP, stopRes)
        assertEquals(1, fakeControl.stopCalls)

        val stopIdleRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_stop_2", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/stop"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_STOP, stopIdleRes)
        val idleStopMd = (qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject)["markdown"]!!
            .jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(idleStopMd.contains("No Running Task Flow"))

        // 5. 空闲后 /开始自动流 99（越界）与 /开始自动流 2（成功）与无参启动
        handler.handleEvent(
            QqBotC2CMessageEvent("m_start_oob", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/\u5F00\u59CB 99"),
            settings,
            credentials,
        )
        val oobMd = (qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject)["markdown"]!!
            .jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(oobMd.contains("1..3"))

        handler.handleEvent(
            QqBotC2CMessageEvent("m_start_ok", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/\u5F00\u59CB\u4EFB\u52A1 2"),
            settings,
            credentials,
        )
        val okStartMd = (qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject)["markdown"]!!
            .jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(okStartMd.contains("Fixed Spot"))

        // 重复 msg_id 幂等去重：绝不二次触发 startProfile
        val startCountBeforeDup = fakeControl.startCalls.size
        val dupStart = handler.handleEvent(
            QqBotC2CMessageEvent("m_start_ok", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/\u5F00\u59CB\u4EFB\u52A1 2"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.IGNORED_DUPLICATE, dupStart)
        assertEquals(startCountBeforeDup, fakeControl.startCalls.size)

        // 6. /钓鱼进度 & /钓鱼小结（含彩色稀有鱼种、停止原因与未识别提示）
        val progRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_prog", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/\u9493\u9C7C\u8FDB\u5EA6"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_FISHING_PROGRESS, progRes)
        val progMd = (qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject)["markdown"]!!
            .jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(progMd.contains("\uD83D\uDFE8"))
        assertTrue(progMd.contains("\uD83D\uDFEA"))
        assertTrue(progMd.contains("Golden Koi"))
        assertTrue(progMd.contains("Not recorded"))
        assertTrue(progMd.contains("2 unidentified"))

        val sumRes = handler.handleEvent(
            QqBotC2CMessageEvent("m_sum", QqBotC2CAuthor(userOpenId = "OWNER_OK"), "/\u9493\u9C7C\u5C0F\u7ED3"),
            settings,
            credentials,
        )
        assertEquals(QqBotCommandOutcome.REPLIED_FISHING_SUMMARY, sumRes)
        val sumMd = (qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject)["markdown"]!!
            .jsonObject["content"]!!.jsonPrimitive.content
        assertTrue(sumMd.contains("Blue Tang"))
        assertTrue(sumMd.contains("1280"))
        assertTrue(sumMd.contains("2 unidentified"))
    }

    @Test
    fun unboundAndUnauthorizedCallersAreDeniedWithZeroLeakAndZeroControlCalls() = runTest {
        val harness = OfflineHttpHarness { call ->
            when {
                call.url.endsWith("/app/getAppAccessToken") ->
                    200 to """{"access_token":"tok_sec","expires_in":7200}"""

                call.url.contains("/v2/users/") && call.url.endsWith("/messages") ->
                    200 to """{"id":"ok_sec"}"""

                else -> 404 to "{}"
            }
        }
        val apiClient = QqBotApiClient(harness.helper, QqBotTokenManager(harness.helper))
        val fakeControl = FakeRemoteControlPort(
            profiles = listOf(QqBotProfileItem(1, "p1", "SecretProfileName", isSelected = true, isRunning = true)),
            running = true,
        )
        val handler = QqBotCommandHandler(
            apiClient = apiClient,
            statusSnapshotProvider = buildRichFishingSnapshotProvider(),
            appVersion = "0.3.7-test",
            zoneId = fixedZone,
            remoteControlPort = fakeControl,
        )

        // A. 未绑定主人 OpenID：任意消息（含普通文本与全部指令）均提醒查看绑定帮助 + 附 /info 按钮，零泄露、零控制调用
        val unboundSettings = NotificationSettings(qqBotAppId = "102010", qqBotOwnerOpenId = "")
        val unboundInputs = listOf("hello", "/\u83DC\u5355", "/\u5F00\u59CB\u81EA\u52A8\u6D41 1", "/\u9493\u9C7C\u8FDB\u5EA6", "/\u9493\u9C7C\u5C0F\u7ED3")
        unboundInputs.forEachIndexed { idx, content ->
            val outcome = handler.handleEvent(
                QqBotC2CMessageEvent("unbound_$idx", QqBotC2CAuthor(userOpenId = "STRANGER_A"), content),
                unboundSettings,
                credentials,
            )
            assertEquals(QqBotCommandOutcome.REPLIED_DENIED_NOT_CONFIGURED, outcome)
            val payload = qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject
            assertTrue("Unbound reminder should attach /info quick button", payload.containsKey("keyboard"))
            val body = payload["markdown"]!!.jsonObject["content"]!!.jsonPrimitive.content
            assertTrue(body.contains("/info"))
            assertFalse(body.contains("SecretProfileName"))
            assertFalse(body.contains("Golden Koi"))
        }

        // B. 已绑定主人 OpenID，非授权账号发全部受保护指令 -> 一律拒绝、零泄露、零控制调用
        val boundSettings = NotificationSettings(qqBotAppId = "102010", qqBotOwnerOpenId = "REAL_OWNER")
        val privilegedInputs = listOf(
            "/\u83DC\u5355",
            "/\u72B6\u6001",
            "/\u5F00\u59CB\u81EA\u52A8\u6D41 1",
            "/\u505C\u6B62\u81EA\u52A8\u6D41",
            "/\u9493\u9C7C\u8FDB\u5EA6",
            "/\u9493\u9C7C\u5C0F\u7ED3",
        )
        privilegedInputs.forEachIndexed { idx, content ->
            val outcome = handler.handleEvent(
                QqBotC2CMessageEvent("unauth_$idx", QqBotC2CAuthor(userOpenId = "ATTACKER_B"), content),
                boundSettings,
                credentials,
            )
            assertEquals(QqBotCommandOutcome.REPLIED_DENIED_UNAUTHORIZED, outcome)
            val payload = qqBotJson.parseToJsonElement(harness.calls.last().body) as JsonObject
            assertFalse("Unauthorized denial should not attach keyboard", payload.containsKey("keyboard"))
            val body = payload["markdown"]!!.jsonObject["content"]!!.jsonPrimitive.content
            assertFalse(body.contains("SecretProfileName"))
            assertFalse(body.contains("Golden Koi"))
            assertFalse(body.contains("REAL_OWNER"))
        }

        assertEquals(0, fakeControl.startCalls.size)
        assertEquals(0, fakeControl.stopCalls)
    }

    @Test
    fun fishingFormatterOmitsUnidentifiedNoticeWhenZeroAndEscapesSpecialChars() {
        val snap = QqBotFishingProgressSnapshot(
            mode = com.aliothmoon.maafw.stats.FishingMode.COASTAL,
            status = FishingSessionRecord.STATUS_INTERRUPTED,
            durationSecs = 300L,
            casts = 20,
            catches = 15,
            catchRatePct = 75.0,
            estimatedCatchesPerHour = 180.0,
            goldCount = 1,
            purpleCount = 2,
            normalCount = 12,
            radiantCount = 0,
            unknownCount = 0,
            unidentifiedCount = 0,
            rareSpecies = listOf(
                com.aliothmoon.maafw.stats.SpeciesStatItem(
                    name = "Gold*Fish_1",
                    rarity = com.aliothmoon.maafw.stats.FishRarity.GOLD,
                    count = 1,
                    radiantCount = 0,
                ),
            ),
            stopOrInterruptReason = "Bag full",
        )
        val rendered = QqBotFishingFormatter.formatFishingProgressReply(snap)
        assertTrue(rendered.markdown.contains("Gold\\*Fish\\_1"))
        assertTrue(rendered.markdown.contains("Bag full"))
        assertFalse("Must not show unidentified notice when count == 0", rendered.markdown.contains("unidentified"))
        assertFalse("Must not use GFM tables", rendered.markdown.contains("| --- |"))
        assertFalse("Must not use fenced code blocks", rendered.markdown.contains("```"))
        assertTrue(rendered.markdown.length <= QqBotMessageFormatter.MARKDOWN_MAX_CHARS)
        assertTrue(rendered.plainText.length <= QqBotMessageFormatter.PLAIN_MAX_CHARS)
    }

    private class FakeRemoteControlPort(
        private val profiles: List<QqBotProfileItem>,
        private var running: Boolean,
    ) : QqBotRemoteControlPort {
        val startCalls = mutableListOf<Int?>()
        var stopCalls: Int = 0

        override suspend fun listProfiles(): List<QqBotProfileItem> = profiles

        override suspend fun startProfile(oneBasedIndex: Int?): QqBotControlResult {
            startCalls += oneBasedIndex
            if (running) {
                return BotControlResult.AlreadyRunning(profiles.firstOrNull { it.isRunning }?.name)
            }
            if (profiles.isEmpty()) return BotControlResult.NoProfiles
            val idx = oneBasedIndex ?: 1
            if (idx !in 1..profiles.size) return BotControlResult.InvalidIndex(idx, profiles.size)
            running = true
            return BotControlResult.Started(profiles[idx - 1].name, idx)
        }

        override suspend fun stopCurrentRun(): QqBotControlResult {
            stopCalls++
            if (!running) return BotControlResult.NotRunning
            running = false
            return BotControlResult.Stopped(profiles.firstOrNull()?.name, "CoastalFish")
        }
    }

    private fun buildRichFishingSnapshotProvider(): QqBotStatusSnapshotProvider {
        val nowMs = 1_765_786_000_000L
        val fishingSession = FishingSessionRecord(
            sessionId = "fs-rich-1",
            dayKey = com.aliothmoon.maafw.stats.serverGameDayKey(nowMs, fixedZone),
            mode = "coastal",
            status = FishingSessionRecord.STATUS_STOPPED,
            startedAtMs = nowMs - 1_200_000L,
            updatedAtMs = nowMs,
            endedAtMs = nowMs,
            durationSecs = 1_200L,
            casts = 62,
            catches = 48,
            goldRarityCatches = 2,
            purpleRarityCatches = 5,
            normalRarityCatches = 39,
            radiantCatches = 1,
            unknownRarityCatches = 2,
            unidentifiedCatches = 2,
            fishCounts = mapOf("Golden Koi" to 2, "Blue Tang" to 5, "Common Carp" to 39),
            fishRarityHints = mapOf("Golden Koi" to "gold", "Blue Tang" to "purple", "Common Carp" to "normal"),
            radiantFishCounts = mapOf("Golden Koi" to 1),
            interruptReason = null,
        )
        val ledger = FishingStatsAggregator.aggregateSessions(listOf(fishingSession))
        return QqBotStatusSnapshotProvider(
            progressSnapshotProvider = { AuthoritativeRunSnapshot(appSessionId = "s-rich") },
            runnerStateProvider = { RunnerState(phase = RunnerPhase.Idle) },
            liveMetricsProvider = { LiveRunMetricsSnapshot() },
            fishingLedgerProvider = { ledger },
            backendProvider = { RemoteBackend.SHIZUKU },
            effectiveRunModeProvider = { RunMode.BACKGROUND },
            privilegedStateProvider = { PrivilegedServiceState.Connected },
            activeProfileNameProvider = { "DailyProfile" },
            profitEstimator = {
                com.aliothmoon.maafw.notification.NotificationReport.ProfitEstimate(
                    directWeightedCoins = 1280L,
                    soupStrategyWeightedCoins = 1650L,
                    soupPotCount = 3,
                )
            },
            clock = { nowMs },
            zoneId = fixedZone,
        )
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

    @Test
    fun statusReplyIncludesDeviceBatteryWhenSampledAndOmitsWhenUnavailable() = runTest {
        val withBattery = buildRunningSnapshotProvider().capture().copy(
            deviceBattery = com.aliothmoon.maafw.notification.NotificationReport.DeviceBattery(
                percent = 64,
                charging = false,
            ),
        )
        val rendered = QqBotCommandFormatter.formatStatusReply(withBattery, zoneId = fixedZone)
        assertTrue(rendered.markdown.contains("Battery"))
        assertTrue(rendered.markdown.contains("64%"))
        assertFalse(rendered.markdown.contains("Charging"))
        assertTrue(rendered.plainText.contains("Battery: 64%"))

        val chargingSnap = withBattery.copy(
            deviceBattery = com.aliothmoon.maafw.notification.NotificationReport.DeviceBattery(
                percent = 88,
                charging = true,
            ),
        )
        val renderedCharging = QqBotCommandFormatter.formatStatusReply(chargingSnap, zoneId = fixedZone)
        assertTrue(renderedCharging.markdown.contains("88% (Charging)"))
        assertTrue(renderedCharging.plainText.contains("88% (Charging)"))

        val withoutBattery = withBattery.copy(deviceBattery = null)
        val renderedNoBat = QqBotCommandFormatter.formatStatusReply(withoutBattery, zoneId = fixedZone)
        assertFalse(renderedNoBat.markdown.contains("Battery"))
        assertFalse(renderedNoBat.plainText.contains("Battery"))
    }
}
