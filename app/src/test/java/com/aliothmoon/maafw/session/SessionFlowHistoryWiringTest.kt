package com.aliothmoon.maafw.session

import com.aliothmoon.maafw.config.InMemoryUserConfigurationStore
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskGroupDefinition
import com.aliothmoon.maafw.domain.TaskLoopGroup
import com.aliothmoon.maafw.domain.TaskLoopGrouping
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.FakeProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.JsonObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 验证队列编辑写通道 [SessionConfigMutationHandler] 与 [TaskLoopGrouping] 的端到端接线：
 * 含往循环组插入任务、设置/解散循环轮次、整组搬迁、独立任务移出循环与 200 副本上限拦截。
 */
class SessionFlowHistoryWiringTest {

    private val emptyJson = JsonObject(emptyMap())
    private val configId = RunConfigurationId("c1")

    private val definition = ProjectDefinition(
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

    private fun createHarness(initialTasks: List<ConfiguredTask>): Pair<SessionConfigMutationHandler, InMemoryUserConfigurationStore> {
        val store = InMemoryUserConfigurationStore(
            UserConfiguration(
                initialized = true,
                activeResourceName = "default",
                configurations = listOf(RunConfiguration(configId, "Main", initialTasks)),
                activeConfigurationId = configId,
            ),
        )
        val handler = SessionConfigMutationHandler(
            projectRepository = FakeProjectRepository(ProjectState.Ready(definition, emptyList())),
            configurationStore = store,
            appSettings = FakeAppSettingsGateway(),
            acknowledgedExperimentalTasks = MutableStateFlow(emptySet()),
            staleResourceNotice = MutableStateFlow(null),
            emitEffect = {},
        )
        return handler to store
    }

    @Test
    fun `handler wires targetLoop insertion SetTaskLoop DropLoopGroupInQueue and DropTaskInQueue`() = runTest {
        val initial = listOf(
            ConfiguredTask("A", instanceId = "a"),
            ConfiguredTask("D", instanceId = "d"),
        )
        val (handler, store) = createHarness(initial)
        val loop = TaskLoopGroup(id = "loop-1", rounds = 3)

        // 1. 向新循环组追加 B 与 C -> 排在队尾且同属 loop-1 (3 轮)
        handler.handle(SessionIntent.ConfirmAddTasks(configId, listOf("B", "C"), targetLoop = loop))
        val afterAdd = store.data.first().configuration(configId)!!.tasks
        assertEquals(listOf("A", "D", "B", "C"), afterAdd.map { it.taskName })
        assertEquals(loop, afterAdd[2].loop)
        assertEquals(loop, afterAdd[3].loop)
        assertNull(afterAdd[0].loop)
        assertNull(afterAdd[1].loop)

        // 2. 整组搬迁 loop-1 到下标 0（A 之前）
        handler.handle(SessionIntent.DropLoopGroupInQueue(configId, "loop-1", targetIndex = 0))
        val afterMoveGroup = store.data.first().configuration(configId)!!.tasks
        assertEquals(listOf("B", "C", "A", "D"), afterMoveGroup.map { it.taskName })
        assertTrue(TaskLoopGrouping.validLoopGroups(afterMoveGroup))

        // 3. 调整轮次到合法值 4，再尝试超限值 102（2 任务上限 101）-> 超限必须被拒
        val memberIds = afterMoveGroup.filter { it.loop?.id == "loop-1" }.map { it.instanceId }.toSet()
        handler.handle(SessionIntent.SetTaskLoop(configId, memberIds, "loop-1", rounds = 4))
        assertEquals(4, store.data.first().configuration(configId)!!.tasks[0].loop?.rounds)

        handler.handle(SessionIntent.SetTaskLoop(configId, memberIds, "loop-1", rounds = 102))
        assertEquals(4, store.data.first().configuration(configId)!!.tasks[0].loop?.rounds)

        // 4. 将 C 移出循环到组后
        val cId = afterMoveGroup[1].instanceId
        handler.handle(SessionIntent.DropTaskInQueue(configId, cId, targetIndex = 2, targetLoop = null))
        val afterDetach = store.data.first().configuration(configId)!!.tasks
        assertEquals(listOf("B", "C", "A", "D"), afterDetach.map { it.taskName })
        assertEquals("loop-1", afterDetach[0].loop?.id)
        assertNull(afterDetach[1].loop)

        // 5. 解散循环（rounds = 1）
        handler.handle(SessionIntent.SetTaskLoop(configId, setOf(afterDetach[0].instanceId), "loop-1", rounds = 1))
        assertTrue(store.data.first().configuration(configId)!!.tasks.all { it.loop == null })
    }
}
