package com.aliothmoon.maafw.domain

import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import com.aliothmoon.maafw.runner.TaskRange
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 自动流循环分组单元测试（对齐上游 MaaPetit PR #1925 `taskLoop.test.ts`）：
 * 覆盖 200 副本上限防爆、连续轮次折叠/展开与还原、安全插入、安全拖拽与整组搬迁、
 * 运行期进度与跨轮状态汇总，以及 [RunPlanBuilder] 展开执行语义。
 */
class TaskLoopGroupingTest {

    private fun task(
        id: String,
        name: String = id,
        enabled: Boolean = true,
        loop: TaskLoopGroup? = null,
        options: Map<String, OptionValue> = emptyMap(),
    ): ConfiguredTask = ConfiguredTask(
        taskName = name,
        enabled = enabled,
        optionValues = options,
        instanceId = id,
        loop = loop,
    )

    private fun baseTasks(): List<ConfiguredTask> = listOf("A", "B", "C", "D").map { task(it) }

    private fun namesOf(list: List<ConfiguredTask>): String = list.joinToString("") { it.taskName }

    @Test
    fun `enforces 200 extra copies cap across setLoop insertTask and duplicateTask`() {
        val four = baseTasks()
        assertEquals(201, TaskLoopGrouping.maxRounds(1))
        assertEquals(101, TaskLoopGrouping.maxRounds(2))
        assertEquals(51, TaskLoopGrouping.maxRounds(4))

        assertTrue(TaskLoopGrouping.validRounds(201, 1))
        assertFalse(TaskLoopGrouping.validRounds(202, 1))
        assertTrue(TaskLoopGrouping.validRounds(101, 2))
        assertFalse(TaskLoopGrouping.validRounds(102, 2))
        assertTrue(TaskLoopGrouping.validRounds(51, 4))
        assertFalse(TaskLoopGrouping.validRounds(52, 4))
        assertFalse(TaskLoopGrouping.validRounds(1, 1))
        assertFalse(TaskLoopGrouping.validRounds(0, 1))
        assertFalse(TaskLoopGrouping.validRounds(-3, 2))

        // 4 个任务设 52 轮（额外 204 副本 > 200）拒绝并返回原列表
        for (invalid in listOf(-1, 0, 52, 202)) {
            assertSame(four, TaskLoopGrouping.setLoop(four, four.map { it.instanceId }.toSet(), "g", invalid))
        }
        // 4 个任务设 51 轮（4 + 200 = 204）允许展开
        val maxed = TaskLoopGrouping.setLoop(four, four.map { it.instanceId }.toSet(), "g", 51)
        assertEquals(204, TaskLoopGrouping.materializeLoops(maxed).size)

        // 达到上限后禁止再往该循环插入或复制成员
        val inserted = TaskLoopGrouping.insertTask(maxed, task("E"), TaskLoopGroup("g", 51))
        assertSame(maxed, inserted)

        val configMaxed = RunConfiguration(RunConfigurationId("c1"), "LoopMax", maxed)
        assertEquals(configMaxed, configMaxed.duplicateTask("A", "A (Copy)"))

        // 单任务 202 轮的空循环目标在插入时被拦截
        val rejectedEmpty = TaskLoopGrouping.insertTask(emptyList(), task("A"), TaskLoopGroup("full", 202))
        assertTrue(rejectedEmpty.isEmpty())
    }

    @Test
    fun `groupRows materializeLoops and restoreLoopRows round-trip with distinct execution IDs`() {
        val tasks = baseTasks()
        val grouped = TaskLoopGrouping.setLoop(tasks, setOf("B", "C"), "group", 3)
        assertTrue(TaskLoopGrouping.validLoopGroups(grouped))

        val uiRows = TaskLoopGrouping.buildQueueRows(grouped) { it.loop }
        assertEquals(3, uiRows.size)
        assertTrue(uiRows[0] is TaskQueueRow.Single)
        val block = uiRows[1] as TaskQueueRow.LoopBlock
        assertEquals(TaskLoopGroup("group", 3), block.loop)
        assertEquals(listOf("B", "C"), block.tasks.map { it.instanceId })
        assertTrue(uiRows[2] is TaskQueueRow.Single)

        val materialized = TaskLoopGrouping.materializeLoops(grouped)
        assertEquals("ABCD", namesOf(grouped))
        assertEquals("ABCBCBCD", namesOf(materialized))
        assertEquals(8, materialized.map { it.instanceId }.toSet().size)
        assertEquals("B~loop2", materialized[3].instanceId)
        assertEquals("B", materialized[3].loopSource)
        assertEquals("B", TaskLoopGrouping.baseInstanceId("B~loop2"))

        // 完整无改动的展开态可以精确还原回原分组
        assertEquals(grouped, TaskLoopGrouping.restoreLoopRows(materialized))

        // 解散循环（rounds = 1）保留全部原任务与顺序
        assertEquals(tasks, TaskLoopGrouping.setLoop(grouped, setOf("B", "C"), "group", 1))
    }

    @Test
    fun `restoreLoopRows keeps edited incomplete or duplicate rounds as independent plain tasks`() {
        val grouped = TaskLoopGrouping.setLoop(baseTasks(), setOf("B", "C"), "group", 3)
        val materialized = TaskLoopGrouping.materializeLoops(grouped)

        // 仅删末尾无关任务 D，前面完整循环组仍可折叠还原
        assertEquals(grouped.subList(0, 3), TaskLoopGrouping.restoreLoopRows(materialized.subList(0, 7)))

        val tamperedCases = listOf(
            // 第 3 轮某副本选项被独立修改
            materialized.map {
                if (it.instanceId == "C~loop3") {
                    it.copy(optionValues = mapOf("mode" to OptionValue.SingleCase("fast")))
                } else {
                    it
                }
            },
            // 第 3 轮某副本 loopSource 不符
            materialized.map {
                if (it.instanceId == "C~loop3") it.copy(loopSource = "wrong") else it
            },
            // 残缺截断与缺失中间副本
            materialized.subList(0, 5),
            materialized.filterNot { it.instanceId == "C~loop2" },
            materialized.filterNot { it.instanceId == "B~loop3" },
        )

        for (caseList in tamperedCases) {
            val restored = TaskLoopGrouping.restoreLoopRows(caseList)
            assertTrue(TaskLoopGrouping.validLoopGroups(restored))
            assertEquals(
                caseList.map { it.copy(loop = null, loopSource = null) },
                restored,
            )
        }
    }

    @Test
    fun `insertTask appends inside target loop before trailing standalone tasks`() {
        val tasks = baseTasks()
        val loop = TaskLoopGroup("new-loop", 3)

        val step1 = TaskLoopGrouping.insertTask(emptyList(), tasks[1], loop)
        val step2 = TaskLoopGrouping.insertTask(step1, tasks[3])
        val step3 = TaskLoopGrouping.insertTask(step2, tasks[2], loop)

        assertEquals("BCD", namesOf(step3))
        assertEquals("BCBCBCD", namesOf(TaskLoopGrouping.materializeLoops(step3)))
        assertEquals(loop, step3[0].loop)
        assertEquals(loop, step3[1].loop)
        assertNull(step3[2].loop)

        // 批量插入整批超限时原子拒绝，不半插入
        val nearLimit = TaskLoopGrouping.setLoop(listOf(task("X"), task("Y")), setOf("X", "Y"), "g", 67)
        // size=2 -> max=101; size=3 -> max=67; size=4 -> max=51 (67 超限!)
        val batchRejected = TaskLoopGrouping.insertTasks(nearLimit, listOf(task("Z"), task("W")), TaskLoopGroup("g", 67))
        assertSame(nearLimit, batchRejected)
    }

    @Test
    fun `dropInQueue and moveLoopRows safely move tasks and whole loops without splitting or nesting`() {
        val rows = TaskLoopGrouping.setLoop(baseTasks(), setOf("B", "C"), "group", 3)

        // 组内交换 B 与 C
        assertEquals("ACBCBCBD", namesOf(TaskLoopGrouping.materializeLoops(TaskLoopGrouping.moveLoopRows(rows, 1, 2))))

        // 将 B 拖出循环放到组后
        val movedOut = TaskLoopGrouping.dropInQueue(
            rows,
            TaskQueueDragSource.SingleTask("B"),
            TaskQueueDropSlot(index = 3, loop = null),
        )
        assertEquals("ACCCBD", namesOf(TaskLoopGrouping.materializeLoops(movedOut)))

        // 将 D 拖入循环内 B 与 C 之间
        val movedIn = TaskLoopGrouping.dropInQueue(
            rows,
            TaskQueueDragSource.SingleTask("D"),
            TaskQueueDropSlot(index = 2, loop = rows[1].loop),
        )
        assertEquals("ABDCBDCBDC", namesOf(TaskLoopGrouping.materializeLoops(movedIn)))

        // 整组搬迁到 D 之后
        val movedWhole = TaskLoopGrouping.dropInQueue(
            rows,
            TaskQueueDragSource.LoopGroup("group"),
            TaskQueueDropSlot(index = 4, loop = null),
        )
        assertEquals("ADBCBCBC", namesOf(TaskLoopGrouping.materializeLoops(movedWhole)))

        // 跨循环拖拽单个任务：把 C 从 group(3轮) 移到 other(2轮)
        val withSecond = TaskLoopGrouping.dropInQueue(
            rows,
            TaskQueueDragSource.SingleTask("D"),
            TaskQueueDropSlot(index = 4, loop = TaskLoopGroup("other", 2)),
        )
        val across = TaskLoopGrouping.dropInQueue(
            withSecond,
            TaskQueueDragSource.SingleTask("C"),
            TaskQueueDropSlot(index = 4, loop = withSecond[3].loop),
        )
        assertEquals("ABBBDCDC", namesOf(TaskLoopGrouping.materializeLoops(across)))

        // 非法操作拦截：把 D 作为独立任务插进 group 中间拆裂循环 -> 拒绝
        assertSame(
            rows,
            TaskLoopGrouping.dropInQueue(
                rows,
                TaskQueueDragSource.SingleTask("D"),
                TaskQueueDropSlot(index = 2, loop = null),
            ),
        )
        // 非法操作拦截：把整组循环拖入另一个循环（嵌套循环） -> 拒绝
        assertSame(
            rows,
            TaskLoopGrouping.dropInQueue(
                rows,
                TaskQueueDragSource.LoopGroup("group"),
                TaskQueueDropSlot(index = 2, loop = rows[1].loop),
            ),
        )
    }

    @Test
    fun `loopStatus and loopRunProgress map later rounds back to original task row`() {
        val rows = TaskLoopGrouping.setLoop(baseTasks(), setOf("B", "C"), "group", 3)

        assertEquals(
            LoopAggregateStatus.RUNNING,
            TaskLoopGrouping.loopStatus(
                rows[1],
                mapOf("B" to LoopAggregateStatus.SUCCEEDED, "B~loop2" to LoopAggregateStatus.RUNNING),
            ),
        )
        assertEquals(
            LoopAggregateStatus.FAILED,
            TaskLoopGrouping.loopStatus(
                rows[1],
                mapOf("B" to LoopAggregateStatus.SUCCEEDED, "B~loop3" to LoopAggregateStatus.FAILED),
            ),
        )

        assertEquals(8, TaskLoopGrouping.loopRunProgress(rows).total)
        val progress = TaskLoopGrouping.loopRunProgress(
            rows,
            mapOf(
                "B" to LoopAggregateStatus.SUCCEEDED,
                "C" to LoopAggregateStatus.SUCCEEDED,
                "B~loop2" to LoopAggregateStatus.RUNNING,
                "C~loop2" to LoopAggregateStatus.PENDING,
            ),
        )
        assertEquals(
            LoopRunProgress(currentIndex = 3, completed = 2, total = 4, runningInstanceId = "B"),
            progress,
        )
    }

    @Test
    fun `RunConfiguration duplicate remaps loop IDs and RunPlanBuilder expands loops for full and From ranges`() {
        val rows = TaskLoopGrouping.setLoop(baseTasks(), setOf("B", "C"), "group", 3)
        val cfg = RunConfiguration(RunConfigurationId("c1"), "Main", rows)

        val duplicated = cfg.duplicate(RunConfigurationId("c2"), "Copy")
        val origLoopId = cfg.tasks[1].loop!!.id
        val dupLoopId = duplicated.tasks[1].loop!!.id
        assertNotEquals(origLoopId, dupLoopId)
        assertEquals(dupLoopId, duplicated.tasks[2].loop!!.id)
        assertEquals(3, duplicated.tasks[1].loop!!.rounds)

        // 序列化兼容往返
        val encoded = AppJson.DefaultEncoded.encodeToString(RunConfiguration.serializer(), cfg)
        val decoded = AppJson.DefaultEncoded.decodeFromString(RunConfiguration.serializer(), encoded)
        assertEquals(cfg, decoded)

        // RunPlanBuilder 展开校验：全量 -> ABCBCBCD，From(C) -> CBCBCD，Only(B) -> B
        val emptyJson = JsonObject(emptyMap())
        val definition = ProjectDefinition(
            name = "demo",
            version = "1",
            controllers = listOf(ControllerDefinition()),
            resources = listOf(ResourceDefinition("default", listOf("./base"))),
            tasks = listOf("A", "B", "C", "D").map { name ->
                TaskDefinition(
                    name = name,
                    entry = "Entry_$name",
                    label = name,
                    description = null,
                    groups = emptyList(),
                    optionNames = emptyList(),
                    pipelineOverride = emptyJson,
                    controllers = emptyList(),
                    resources = emptyList(),
                    defaultCheck = true,
                )
            },
            groups = listOf(TaskGroupDefinition(name = "ungrouped", isUngrouped = true)),
            options = emptyMap(),
            templates = emptyList(),
        )
        val userCfg = UserConfiguration(
            initialized = true,
            activeResourceName = "default",
            configurations = listOf(cfg),
            activeConfigurationId = cfg.id,
        )

        val fullPlan = RunPlanBuilder.build(definition, userCfg, emitDebugLog = false) as RunPlanResult.Success
        assertEquals("ABCBCBCD", fullPlan.plan.tasks.joinToString("") { it.taskName })
        assertEquals(8, fullPlan.plan.tasks.map { it.taskInstanceId }.toSet().size)

        val fromC = RunPlanBuilder.build(definition, userCfg, range = TaskRange.From("C"), emitDebugLog = false) as RunPlanResult.Success
        assertEquals("CBCBCD", fromC.plan.tasks.joinToString("") { it.taskName })

        val onlyB = RunPlanBuilder.build(definition, userCfg, range = TaskRange.Only("B"), emitDebugLog = false) as RunPlanResult.Success
        assertEquals("B", onlyB.plan.tasks.joinToString("") { it.taskName })
    }
}
