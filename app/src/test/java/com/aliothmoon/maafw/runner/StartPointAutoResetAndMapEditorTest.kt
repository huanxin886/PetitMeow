package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.map.IslandMapRepository
import com.aliothmoon.maafw.map.IslandMapViewModel
import com.aliothmoon.maafw.map.MapFilterConstants
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.pi.PiNormalizedConfigResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceUntilIdle
import kotlinx.coroutines.test.resetMain
import kotlinx.coroutines.test.runTest
import kotlinx.coroutines.test.setMain
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

/**
 * 校验统一导航开始点闭环：
 * 1) `@@PETIT:METRIC@@` 收到 `event=start_point_calibrated` 后通过 [StartPointOptionResetBus] 与
 *    [RunLauncher.resetTaskSwitchOption] 自动将对应 `*_InitStartPoint` 开关重置为 `off` 并清除历史记忆；
 * 2) 全部 6 个任务的 `*_InitStartPoint` 均受 [ConfigurationResolver.NON_INHERITED_REMEMBERED_OPTIONS] 保护；
 * 3) 地图编辑器 [IslandMapViewModel.setTaskStartPoint] / [IslandMapViewModel.removeTaskStartPoint]
 *    正确落盘与去重 `user_overrides.json` 中的 `start_points`。
 */
@OptIn(ExperimentalCoroutinesApi::class)
class StartPointAutoResetAndMapEditorTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private val testDispatcher = StandardTestDispatcher()

    @Before
    fun setUp() {
        Dispatchers.setMain(testDispatcher)
    }

    @After
    fun tearDown() {
        Dispatchers.resetMain()
    }

    @Test
    fun `start_point_calibrated metric dispatches auto-reset and flips InitStartPoint off`() {
        val cfgId = RunConfigurationId("cfg-sp-1")
        val initial = UserConfiguration(
            initialized = true,
            activeConfigurationId = cfgId,
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "鱼塘方案",
                    tasks = listOf(
                        ConfiguredTask(
                            taskName = "PetitInlandLakeFishing",
                            enabled = true,
                            optionValues = mapOf(
                                "PondFish_MapNavToStart" to OptionValue.SingleCase("on"),
                                "PondFish_InitStartPoint" to OptionValue.SingleCase("on"),
                            ),
                            instanceId = "pond-1",
                        ),
                    ),
                ),
            ),
            rememberedTaskOptions = mapOf(
                "PetitInlandLakeFishing" to mapOf(
                    "PondFish_InitStartPoint" to OptionValue.SingleCase("on"),
                    "PondFish_MapNavToStart" to OptionValue.SingleCase("on"),
                ),
            ),
        )

        var current = initial
        val execId = "exec-sp-auto-reset"
        StartPointOptionResetBus.register(execId) { taskName, optionName, resetValue ->
            current = RunLauncher.resetTaskSwitchOption(current, cfgId, taskName, optionName, resetValue)
        }
        try {
            val payload = ParsedMetricPayload(
                extras = mapOf(
                    "event" to "start_point_calibrated",
                    "task_tag" to "pond_fishing",
                    "task_name" to "PetitInlandLakeFishing",
                    "reset_option" to "PondFish_InitStartPoint",
                    "reset_value" to "off",
                ),
            )
            assertTrue(StartPointOptionResetBus.onMetricPayload(payload, execId))
        } finally {
            StartPointOptionResetBus.unregister(execId)
        }

        val updatedTask = current.configurations.single().tasks.single()
        assertEquals(OptionValue.SingleCase("off"), updatedTask.optionValues["PondFish_InitStartPoint"])
        assertEquals(OptionValue.SingleCase("on"), updatedTask.optionValues["PondFish_MapNavToStart"])
        val remembered = current.rememberedTaskOptions["PetitInlandLakeFishing"].orEmpty()
        assertFalse("PondFish_InitStartPoint" in remembered)
        assertEquals(OptionValue.SingleCase("on"), remembered["PondFish_MapNavToStart"])
    }

    @Test
    fun `all six InitStartPoint options are excluded from inherited remembered options`() {
        val expected = setOf(
            "CoastalFish_InitStartPoint",
            "RiverFish_InitStartPoint",
            "PondFish_InitStartPoint",
            "CoastalPickup_InitStartPoint",
            "Wood_InitStartPoint",
            "Flower_InitStartPoint",
        )
        assertEquals(expected, ConfigurationResolver.INIT_START_POINT_OPTIONS)
        assertTrue(ConfigurationResolver.NON_INHERITED_REMEMBERED_OPTIONS.containsAll(expected))
    }

    @Test
    fun `IslandMapViewModel persists deduplicated TaskStartPoint entries and removes cleanly`() =
        runTest(testDispatcher) {
            val piRoot = tempFolder.newFolder("pi_start_points")
            val islandDir = File(IslandMapRepository.islandsRoot(piRoot), "isle_sp_01").apply { mkdirs() }
            File(islandDir, IslandMapRepository.FILE_PANO_META).writeText(
                """{"island_id":"isle_sp_01","display_name":"StartIsle","updated_at":"2026-12-24T00:00:00Z","grid_w":24,"grid_h":24,"tile_size_px":32,"pano_w":768,"pano_h":768}""",
                Charsets.UTF_8,
            )
            File(islandDir, IslandMapRepository.FILE_OBJECTS).writeText("""[]""", Charsets.UTF_8)

            val repo = IslandMapRepository(piRoot)
            val vm = IslandMapViewModel(repository = repo, ioDispatcher = testDispatcher)
            advanceUntilIdle()

            vm.setTaskStartPoint(10.256f, 14.744f, MapFilterConstants.TASK_POND_FISHING)
            advanceUntilIdle()
            vm.setTaskStartPoint(12.50f, 9.25f, MapFilterConstants.TASK_POND_FISHING)
            advanceUntilIdle()
            vm.setTaskStartPoint(4.00f, 18.00f, MapFilterConstants.TASK_FLOWER_PICKING)
            advanceUntilIdle()

            val persisted = repo.loadOverrides("isle_sp_01").startPoints
            assertEquals(2, persisted.size)
            val pondPt = persisted.single { it.taskTag == MapFilterConstants.TASK_POND_FISHING }
            assertEquals(12.5f, pondPt.x, 1e-3f)
            assertEquals(9.25f, pondPt.y, 1e-3f)

            vm.removeTaskStartPoint(MapFilterConstants.TASK_POND_FISHING)
            advanceUntilIdle()
            val afterRemove = repo.loadOverrides("isle_sp_01").startPoints
            assertEquals(1, afterRemove.size)
            assertEquals(MapFilterConstants.TASK_FLOWER_PICKING, afterRemove.single().taskTag)
        }

    @Test
    fun `checkpoint density validates low medium high without drifting S1 semantic hash`() {
        val base = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            JsonObject(mapOf("map_nav_to_start" to JsonPrimitive(true))),
        ) as PiNormalizedConfigResult.Valid

        for (density in listOf("low", "medium", "high")) {
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                JsonObject(
                    mapOf(
                        "map_nav_to_start" to JsonPrimitive(true),
                        "map_checkpoint_density" to JsonPrimitive(density),
                    ),
                ),
            )
            assertTrue("expected valid for $density", res is PiNormalizedConfigResult.Valid)
            assertEquals(base.semanticHash, (res as PiNormalizedConfigResult.Valid).semanticHash)
        }

        val badEnum = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            JsonObject(
                mapOf(
                    "map_nav_to_start" to JsonPrimitive(true),
                    "map_checkpoint_density" to JsonPrimitive("ultra"),
                ),
            ),
        )
        assertTrue(badEnum is PiNormalizedConfigResult.Rejected)
        assertEquals(
            PiConfigErrorCode.CONFIG_INVALID_ENUM,
            (badEnum as PiNormalizedConfigResult.Rejected).errorCode,
        )

        for (timeoutS in listOf(15, 90, 240, 600)) {
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                JsonObject(
                    mapOf(
                        "map_nav_to_start" to JsonPrimitive(true),
                        "map_nav_timeout_s" to JsonPrimitive(timeoutS),
                    ),
                ),
            )
            assertTrue("expected valid for timeout=$timeoutS", res is PiNormalizedConfigResult.Valid)
            assertEquals(base.semanticHash, (res as PiNormalizedConfigResult.Valid).semanticHash)
        }

        val badRange = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            JsonObject(
                mapOf(
                    "map_nav_to_start" to JsonPrimitive(true),
                    "map_nav_timeout_s" to JsonPrimitive(10),
                ),
            ),
        )
        assertTrue(badRange is PiNormalizedConfigResult.Rejected)
        assertEquals(
            PiConfigErrorCode.CONFIG_OUT_OF_RANGE,
            (badRange as PiNormalizedConfigResult.Rejected).errorCode,
        )

        val badType = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            JsonObject(
                mapOf(
                    "map_nav_to_start" to JsonPrimitive(true),
                    "map_nav_timeout_s" to JsonPrimitive("fast"),
                ),
            ),
        )
        assertTrue(badType is PiNormalizedConfigResult.Rejected)
        assertEquals(
            PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            (badType as PiNormalizedConfigResult.Rejected).errorCode,
        )
    }
}
