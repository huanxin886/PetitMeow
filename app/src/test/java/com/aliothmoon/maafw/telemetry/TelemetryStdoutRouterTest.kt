package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.maa.MaaMsg
import com.aliothmoon.maafw.notification.NotificationEventBridge
import com.aliothmoon.maafw.overlay.buildLiveDebugUiState
import com.aliothmoon.maafw.runner.LiveRunMetricsAccumulator
import com.aliothmoon.maafw.runner.RunnerEvent
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ALLOWED_CATEGORIES
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class TelemetryStdoutRouterTest {

    private val safeTagRegex = Regex("^[A-Za-z0-9_]{1,48}$")

    private fun newRunAndTask(
        runId: String = "run-h3",
        taskId: String = "ClaimMailNative",
        instanceId: String = "inst-1",
        attempt: Int = 1,
    ): Pair<LocalRunState, LocalTaskState> {
        val run = LocalRunState(
            runId = runId,
            startedAtMs = 1_000L,
            backend = "shizuku",
            displayMode = "background",
            resolution = "720p",
            safeInsets = "0,0,0,0",
            inferenceEp = "cpu",
        )
        val task = LocalTaskState(
            index = 0,
            taskId = taskId,
            instanceId = instanceId,
            attempt = attempt,
            label = taskId,
            group = "daily",
            startedAtMs = 1_000L,
        )
        run.activeTask = task
        return run to task
    }

    @Test
    fun pairsNativeRecognitionActionWaitFreezesAndPipelineNodesWithCategoryMappingAndSafeTags() {
        var nowMs = 10_000L
        var nowNs = 1_000_000_000L
        val acc = LiveRunMetricsAccumulator(clock = { nowMs })
        acc.beginRun("run-h3", startedAtMs = nowMs)
        acc.onTaskStarted("ClaimMailNative", "Claim Mail")
        val (run, task) = newRunAndTask(taskId = "ClaimMailNative")

        fun cb(msg: String, details: String) {
            TelemetryStdoutRouter.routeCallback(run, msg, details, acc, nanoClock = { nowNs })
        }

        // 1. Node 1：手机菜单识别 + 点击 + 冷却等待（details 自带 elapsed 毫秒）
        cb(MaaMsg.NODE_PIPELINE_NODE_STARTING, """{"task_id":1,"node_id":101,"name":"OpenPhone_Mail"}""")
        cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"task_id":1,"reco_id":201,"name":"Phone_MailIcon"}""")
        nowNs += 45_000_000L // +45ms
        cb(MaaMsg.NODE_RECOGNITION_SUCCEEDED, """{"task_id":1,"reco_id":201,"name":"Phone_MailIcon"}""")

        cb(MaaMsg.NODE_ACTION_STARTING, """{"task_id":1,"action_id":301,"name":"Phone_ClickMail"}""")
        nowNs += 25_000_000L // +25ms
        cb(MaaMsg.NODE_ACTION_SUCCEEDED, """{"task_id":1,"action_id":301,"name":"Phone_ClickMail"}""")

        cb(MaaMsg.NODE_WAIT_FREEZES_STARTING, """{"task_id":1,"wf_id":401,"name":"Mail_OpenWait"}""")
        nowNs += 500_000_000L // 即使时钟推进 500ms，details.elapsed=320.5 优先
        cb(MaaMsg.NODE_WAIT_FREEZES_SUCCEEDED, """{"task_id":1,"wf_id":401,"name":"Mail_OpenWait","elapsed":320.5}""")
        cb(MaaMsg.NODE_PIPELINE_NODE_SUCCEEDED, """{"task_id":1,"node_id":101,"name":"OpenPhone_Mail"}""")

        // 2. Node 2：守护弹窗识别与动作 + 通用视觉/OCR（含 Meteor/Badge 与特殊字符/长数字/中文名）+ 动作点击与通用动作
        cb(MaaMsg.NODE_PIPELINE_NODE_STARTING, """{"task_id":1,"node_id":102,"name":"Guard_DismissReward"}""")
        cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"task_id":1,"reco_id":202,"name":"Guard/DismissReward-Modal"}""")
        nowNs += 60_000_000L // +60ms
        cb(MaaMsg.NODE_RECOGNITION_FAILED, """{"task_id":1,"reco_id":202,"name":"Guard/DismissReward-Modal"}""")

        cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"task_id":1,"reco_id":203,"name":"Meteor_Badge_123456789_VeryLongNodeNameForTruncationCheck"}""")
        nowNs += 80_000_000L // +80ms
        cb(MaaMsg.NODE_RECOGNITION_SUCCEEDED, """{"task_id":1,"reco_id":203,"name":"Meteor_Badge_123456789_VeryLongNodeNameForTruncationCheck"}""")

        cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"task_id":1,"reco_id":204,"name":"纯中文节点"}""")
        nowNs += 15_000_000L // +15ms
        cb(MaaMsg.NODE_RECOGNITION_SUCCEEDED, """{"task_id":1,"reco_id":204,"name":"纯中文节点"}""")

        cb(MaaMsg.NODE_ACTION_STARTING, """{"task_id":1,"action_id":302,"name":"DismissReward_Close"}""")
        nowNs += 30_000_000L // +30ms
        cb(MaaMsg.NODE_ACTION_SUCCEEDED, """{"task_id":1,"action_id":302,"name":"DismissReward_Close"}""")

        cb(MaaMsg.NODE_ACTION_STARTING, """{"task_id":1,"action_id":303,"name":"Mail_ClickClaimAll"}""")
        nowNs += 55_000_000L // +55ms
        cb(MaaMsg.NODE_ACTION_SUCCEEDED, """{"task_id":1,"action_id":303,"name":"Mail_ClickClaimAll"}""")

        cb(MaaMsg.NODE_ACTION_STARTING, """{"task_id":1,"action_id":304,"name":"Mail_ClaimComplete"}""")
        nowNs += 20_000_000L // +20ms
        cb(MaaMsg.NODE_ACTION_FAILED, """{"task_id":1,"action_id":304,"name":"Mail_ClaimComplete"}""")

        // 旧单体包装节点（与 task.taskId 同名）在 Node.Action 中必须被跳过
        cb(MaaMsg.NODE_ACTION_STARTING, """{"task_id":1,"action_id":305,"name":"ClaimMailNative"}""")
        nowNs += 100_000_000L
        cb(MaaMsg.NODE_ACTION_SUCCEEDED, """{"task_id":1,"action_id":305,"name":"ClaimMailNative"}""")

        // WaitFreezes 取消态无 elapsed，回退 nanoClock() 差值并正确清理 pending 表
        cb(MaaMsg.NODE_WAIT_FREEZES_STARTING, """{"task_id":1,"wf_id":402,"name":"Mail_PostWait"}""")
        nowNs += 110_000_000L // +110ms
        cb(MaaMsg.NODE_WAIT_FREEZES_CANCELLED, """{"task_id":1,"wf_id":402,"name":"Mail_PostWait"}""")

        cb(MaaMsg.NODE_PIPELINE_NODE_SUCCEEDED, """{"task_id":1,"node_id":102,"name":"Guard_DismissReward"}""")

        // 校验步数、命中数与 pending 计时器已完全结账归零
        assertEquals(2, task.stepCount)
        assertEquals(2, task.nativeNodeCount)
        assertEquals(2, task.nativePipelineHitCount)
        assertEquals(2, acc.snapshot().stepCount)
        assertTrue(task.pendingNodeStartNs.isEmpty())
        assertTrue(task.pendingRecoStartNs.isEmpty())
        assertTrue(task.pendingActionStartNs.isEmpty())
        assertTrue(task.pendingWaitFreezesStartNs.isEmpty())

        // 校验聚合快照：总节点耗时 = (45+25+500) + (60+80+15+30+55+20+100+110) = 570 + 470 = 1040ms
        val snap = task.opTimingAggregator.snapshot()
        assertTrue(snap.hasAnyTiming)
        assertEquals(2, snap.totalRounds)
        assertEquals(1040.0, snap.elapsedMs, 1e-6)

        val byTag = snap.opTimings.associateBy { it.tag }
        assertFalse("Wrapper action matching taskId must be skipped", byTag.keys.any { it == "act_ClaimMailNative" })

        assertEquals("phone_menu", byTag["reco_Phone_MailIcon"]?.cat)
        assertEquals(45.0, byTag["reco_Phone_MailIcon"]!!.totalMs, 1e-6)

        assertEquals("phone_menu", byTag["act_Phone_ClickMail"]?.cat)
        assertEquals(25.0, byTag["act_Phone_ClickMail"]!!.totalMs, 1e-6)

        assertEquals("sleep_wait", byTag["wf_Mail_OpenWait"]?.cat)
        assertEquals(320.5, byTag["wf_Mail_OpenWait"]!!.totalMs, 1e-6)

        assertEquals("guard_overlay", byTag["reco_Guard_DismissReward_Modal"]?.cat)
        assertEquals(1L, byTag["reco_Guard_DismissReward_Modal"]!!.errors)
        assertEquals(60.0, byTag["reco_Guard_DismissReward_Modal"]!!.totalMs, 1e-6)

        assertEquals("guard_overlay", byTag["act_DismissReward_Close"]?.cat)
        assertEquals(30.0, byTag["act_DismissReward_Close"]!!.totalMs, 1e-6)

        assertEquals("touch", byTag["act_Mail_ClickClaimAll"]?.cat)
        assertEquals(55.0, byTag["act_Mail_ClickClaimAll"]!!.totalMs, 1e-6)

        assertEquals("action", byTag["act_Mail_ClaimComplete"]?.cat)
        assertEquals(1L, byTag["act_Mail_ClaimComplete"]!!.errors)

        assertEquals("sleep_wait", byTag["wf_Mail_PostWait"]?.cat)
        assertEquals(0L, byTag["wf_Mail_PostWait"]!!.errors)
        assertEquals(110.0, byTag["wf_Mail_PostWait"]!!.totalMs, 1e-6)

        assertEquals("ocr", byTag["reco_node"]?.cat)
        assertEquals(15.0, byTag["reco_node"]!!.totalMs, 1e-6)

        // 所有生成的 tag 必须通过 18 类白名单和 SAFE_TELEMETRY_TAG_RE，且外发摘要无任何降级成 "other"
        for (op in snap.opTimings) {
            assertTrue("cat ${op.cat} must be in 18 allowed categories", op.cat in OP_TIMING_ALLOWED_CATEGORIES)
            assertTrue("tag ${op.tag} must match SAFE_TELEMETRY_TAG_RE", safeTagRegex.matches(op.tag))
        }
        val safeSummary = task.opTimingAggregator.toSafeTelemetrySummary()
        assertNotNull(safeSummary)
        assertTrue(safeSummary!!.topOps.none { it.tag == "other" })
        assertFalse(safeSummary.topOps.any { it.tag.contains("123456789") })

        // 实时指标同步至 LiveDebugPanel 与 U3 通知瓶颈摘要
        val liveSnap = acc.snapshot()
        assertEquals(2, liveSnap.totalRounds)
        assertEquals("wf_Mail_OpenWait", liveSnap.taskOpTimings.first().tag)

        val liveDebugUi = buildLiveDebugUiState(liveSnap, nowMs = nowMs + 500L)
        assertEquals(2, liveDebugUi.roundIndex)
        assertEquals(listOf("wf_Mail_OpenWait", "wf_Mail_PostWait"), liveDebugUi.roundTopOps.take(2).map { it.tag })

        val u3Bottlenecks = NotificationEventBridge.extractTopBottlenecks(liveSnap, limit = 2)
        assertEquals(listOf("wf_Mail_OpenWait", "wf_Mail_PostWait"), u3Bottlenecks.map { it.tag })
    }

    @Test
    fun cleansUpOnCancelMalformedPayloadsAndCapsPendingTimersAt128() {
        var nowNs = 10_000_000L
        val acc = LiveRunMetricsAccumulator(clock = { 2_000L })
        val (run, task) = newRunAndTask()

        fun cb(msg: String, details: String) {
            TelemetryStdoutRouter.routeCallback(run, msg, details, acc, nanoClock = { nowNs })
        }

        // 取消态应移除 pending 条目并记为非错误
        cb(MaaMsg.NODE_PIPELINE_NODE_STARTING, """{"node_id":1,"name":"Mail_CancelNode"}""")
        cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"reco_id":11,"name":"Mail_CancelReco"}""")
        cb(MaaMsg.NODE_ACTION_STARTING, """{"action_id":21,"name":"Mail_CancelClick"}""")
        nowNs += 50_000_000L
        cb(MaaMsg.NODE_RECOGNITION_CANCELLED, """{"reco_id":11,"name":"Mail_CancelReco"}""")
        cb(MaaMsg.NODE_ACTION_CANCELLED, """{"action_id":21,"name":"Mail_CancelClick"}""")
        cb(MaaMsg.NODE_PIPELINE_NODE_CANCELLED, """{"node_id":1,"name":"Mail_CancelNode"}""")

        assertTrue(task.pendingNodeStartNs.isEmpty())
        assertTrue(task.pendingRecoStartNs.isEmpty())
        assertTrue(task.pendingActionStartNs.isEmpty())
        assertEquals(0, task.opTimingAggregator.snapshot().totalRounds)
        assertEquals(50.0, task.opTimingAggregator.snapshot().elapsedMs, 1e-6)
        assertTrue(task.opTimingAggregator.snapshot().opTimings.all { it.errors == 0L })

        // 孤立终态与畸形 JSON 安全忽略不抛异常
        cb(MaaMsg.NODE_RECOGNITION_SUCCEEDED, "{not-json")
        cb(MaaMsg.NODE_RECOGNITION_SUCCEEDED, """{"reco_id":9999,"name":"Orphan"}""")
        cb(MaaMsg.NODE_ACTION_FAILED, """{"action_id":9999,"name":"Orphan"}""")
        cb(MaaMsg.NODE_WAIT_FREEZES_CANCELLED, """{"wf_id":9999,"name":"Orphan"}""")
        assertEquals(2, task.opTimingAggregator.snapshot().opTimings.size)

        // 超过 128 条未结账 Starting 必须按有界上限淘汰最老条目，防止异常丢包泄漏
        for (i in 1L..160L) {
            nowNs += 1_000_000L
            cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"reco_id":$i,"name":"LeakNode_$i"}""")
        }
        assertEquals(128, task.pendingRecoStartNs.size)
        assertFalse(1L in task.pendingRecoStartNs)
        assertTrue(160L in task.pendingRecoStartNs)
    }

    @Test
    fun hasAgentOpTimingSuppressesNativeSamplesAndPreventsDoubleCounting() {
        var nowNs = 100_000_000L
        val acc = LiveRunMetricsAccumulator(clock = { 5_000L })
        acc.beginRun("run-legacy", startedAtMs = 5_000L)
        acc.onTaskStarted("PetitCoastalFishing", "Coastal Fishing")
        val (run, task) = newRunAndTask(
            runId = "run-legacy",
            taskId = "PetitCoastalFishing",
            instanceId = "inst-fish",
            attempt = 1,
        )

        fun cb(msg: String, details: String) {
            TelemetryStdoutRouter.routeCallback(run, msg, details, acc, nanoClock = { nowNs })
        }

        // 1. 老 C++ 任务启动前期先触发入口原生节点回调
        cb(MaaMsg.NODE_PIPELINE_NODE_STARTING, """{"node_id":1,"name":"PetitCoastalFishing"}""")
        cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"reco_id":10,"name":"EntryReco"}""")
        nowNs += 30_000_000L
        cb(MaaMsg.NODE_RECOGNITION_SUCCEEDED, """{"reco_id":10,"name":"EntryReco"}""")
        assertFalse(task.hasAgentOpTiming)
        assertEquals(1, task.opTimingAggregator.snapshot().opTimings.size)
        assertEquals(1, acc.snapshot().taskOpTimings.size)

        // 2. C++ Agent 输出 task_timing 后置 hasAgentOpTiming=true、清空 pending timers 并切换权威数据
        val taskTimingLine =
            """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitCoastalFishing","action":"PetitFishLoop","domain":"fishing","rounds":8,"elapsed_ms":4200.0,"metric_run":"run-legacy","metric_instance":"inst-fish","metric_attempt":"1","metric_seq":"1","ops":[{"cat":"inference","tag":"fish_det","n":16,"err":0,"total_ms":320.0,"excl_ms":320.0,"avg_ms":20.0,"max_ms":35.0}]}"""
        TelemetryStdoutRouter.routeAgentOutput(run, RunnerEvent.AgentOutput(taskTimingLine, fromStderr = false), acc)

        assertTrue(task.hasAgentOpTiming)
        assertTrue(task.pendingNodeStartNs.isEmpty())

        // 3. 尾声原生回调必须被彻底忽略，零双计
        nowNs += 500_000_000L
        cb(MaaMsg.NODE_RECOGNITION_STARTING, """{"reco_id":11,"name":"PostReco"}""")
        nowNs += 100_000_000L
        cb(MaaMsg.NODE_RECOGNITION_SUCCEEDED, """{"reco_id":11,"name":"PostReco"}""")
        cb(MaaMsg.NODE_PIPELINE_NODE_SUCCEEDED, """{"node_id":1,"name":"PetitCoastalFishing"}""")

        val taskSnap = task.opTimingAggregator.snapshot()
        assertEquals(4200.0, taskSnap.elapsedMs, 1e-6)
        assertEquals(8, taskSnap.totalRounds)
        assertEquals(listOf("fish_det"), taskSnap.opTimings.map { it.tag })

        val liveSnap = acc.snapshot()
        assertEquals(8, liveSnap.totalRounds)
        assertEquals(listOf("fish_det"), liveSnap.taskOpTimings.map { it.tag })
    }

    @Test
    fun preservesPipelineNodeFailedAttributionForRecognitionAndActionStages() {
        var nowNs = 1_000_000L
        val acc = LiveRunMetricsAccumulator(clock = { 3_000L })

        // 场景 A：无 node_details -> 归因 recognition / NODE_RECO_TIMEOUT
        val (runReco, taskReco) = newRunAndTask(taskId = "ClaimEventsNative")
        TelemetryStdoutRouter.routeCallback(
            runReco,
            MaaMsg.NODE_PIPELINE_NODE_STARTING,
            """{"node_id":51,"name":"Events_FindTab"}""",
            acc,
            nanoClock = { nowNs },
        )
        nowNs += 90_000_000L
        TelemetryStdoutRouter.routeCallback(
            runReco,
            MaaMsg.NODE_PIPELINE_NODE_FAILED,
            """{"node_id":51,"name":"Events_FindTab"}""",
            acc,
            nanoClock = { nowNs },
        )
        assertEquals("Events_FindTab", taskReco.failureNode)
        assertEquals("recognition", taskReco.failureStage)
        assertEquals("NODE_RECO_TIMEOUT", taskReco.errorCode)
        assertEquals("Node failed: Events_FindTab (recognition)", taskReco.errorMessage)
        assertTrue(runReco.recentLogs.last().contains("NODE_FAILED Events_FindTab (recognition)"))
        assertEquals(90.0, taskReco.opTimingAggregator.snapshot().elapsedMs, 1e-6)
        assertEquals(0, taskReco.opTimingAggregator.snapshot().totalRounds)

        // 场景 B：带 node_details.name -> 归因 action / NODE_ACTION_FAILED
        val (runAct, taskAct) = newRunAndTask(taskId = "RedeemCodesNative")
        TelemetryStdoutRouter.routeCallback(
            runAct,
            MaaMsg.NODE_PIPELINE_NODE_FAILED,
            """{"node_id":52,"name":"Redeem_Search","node_details":{"name":"Redeem_ConfirmBtn"}}""",
            acc,
            nanoClock = { nowNs },
        )
        assertEquals("Redeem_ConfirmBtn", taskAct.failureNode)
        assertEquals("action", taskAct.failureStage)
        assertEquals("NODE_ACTION_FAILED", taskAct.errorCode)
        assertEquals("Node failed: Redeem_ConfirmBtn (action)", taskAct.errorMessage)
        assertTrue(runAct.recentLogs.last().contains("NODE_FAILED Redeem_ConfirmBtn (action)"))

        // 无 activeTask 时安全 no-op
        runAct.activeTask = null
        TelemetryStdoutRouter.routeCallback(runAct, MaaMsg.NODE_PIPELINE_NODE_STARTING, """{"node_id":99}""", acc)
        assertNull(runAct.activeTask)
    }

    @Test
    fun auxiliaryLeafTaskTimingDoesNotHijackNativePipelineTelemetry() {
        var nowNs = 10_000_000L
        val (run, task) = newRunAndTask(taskId = "PetitClaimMail", runId = "run-leaf", instanceId = "inst-mail")
        val acc = LiveRunMetricsAccumulator(clock = { 4_000L })
        acc.beginRun("run-leaf", 4_000L)

        // 1. 先执行一个声明式识别节点
        TelemetryStdoutRouter.routeCallback(
            run, MaaMsg.NODE_RECOGNITION_STARTING, """{"reco_id":1,"name":"PetitClaimMail_InMailHeader"}""",
            acc, nanoClock = { nowNs },
        )
        nowNs += 30_000_000L
        TelemetryStdoutRouter.routeCallback(
            run, MaaMsg.NODE_RECOGNITION_SUCCEEDED, """{"reco_id":1,"name":"PetitClaimMail_InMailHeader"}""",
            acc, nanoClock = { nowNs },
        )

        // 2. 即使收到辅助薄叶子动作发出的 task_timing，也必须被双重兜底忽略，绝不置位 hasAgentOpTiming
        val leafTimingLine =
            """@@PETIT:METRIC@@ {"event":"task_timing","schema_version":2,"task":"PetitClaimMail","action":"PetitGuardInterruptAction","rounds":0,"elapsed_ms":12.0,"metric_run":"run-leaf","metric_instance":"inst-mail","metric_attempt":"1","metric_seq":"1","ops":[]}"""
        TelemetryStdoutRouter.routeAgentOutput(run, RunnerEvent.AgentOutput(leafTimingLine, fromStderr = false), acc)
        assertFalse(task.hasAgentOpTiming)

        // 3. 后续原生动作节点耗时必须继续被正常采集，不被截断
        TelemetryStdoutRouter.routeCallback(
            run, MaaMsg.NODE_ACTION_STARTING, """{"action_id":2,"name":"PetitClaimMail_ClaimDaily"}""",
            acc, nanoClock = { nowNs },
        )
        nowNs += 45_000_000L
        TelemetryStdoutRouter.routeCallback(
            run, MaaMsg.NODE_ACTION_SUCCEEDED, """{"action_id":2,"name":"PetitClaimMail_ClaimDaily"}""",
            acc, nanoClock = { nowNs },
        )

        val tags = task.opTimingAggregator.snapshot().opTimings.map { it.tag }.toSet()
        assertTrue("reco_PetitClaimMail_InMailHeader" in tags)
        assertTrue("act_PetitClaimMail_ClaimDaily" in tags)
    }
}
