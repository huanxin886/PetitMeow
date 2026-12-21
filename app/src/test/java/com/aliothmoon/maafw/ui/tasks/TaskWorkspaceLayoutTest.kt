package com.aliothmoon.maafw.ui.tasks

import androidx.compose.ui.graphics.Color
import com.aliothmoon.maafw.domain.ResolvedConfiguredTask
import com.aliothmoon.maafw.domain.TaskCatalogGroup
import com.aliothmoon.maafw.domain.TaskCatalogItem
import com.aliothmoon.maafw.theme.MaaTone
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * 守住主任务页精简约束：移除顶部快捷预设条与任务分组筛选胶囊条后，
 * 保留配置方案选择列表（含预设入口）、就绪/温控提示条、实时进度条与全量任务列表分组元数据。
 */
class TaskWorkspaceLayoutTest {

    private val defaultLabels = mapOf(
        GROUP_KEY_GAME_CONTROL to "Game Control",
        GROUP_KEY_ROUTINE to "Daily Routine",
        GROUP_KEY_PERIODIC to "Auto Fishing",
        GROUP_KEY_GATHERING to "Auto Gathering",
        GROUP_KEY_CRAFTING to "Cooking & Crafting",
        GROUP_KEY_MAPPING to "Mapping & Tools",
        GROUP_KEY_ASSIST to "Assist",
        GROUP_KEY_DEVELOPER to "Developer",
        GROUP_KEY_UNGROUPED to "Ungrouped",
    )

    private val toneByKey = mapOf(
        GROUP_KEY_GAME_CONTROL to MaaTone(Color(0xFF111111), Color(0xFFEEEEEE)),
        GROUP_KEY_ROUTINE to MaaTone(Color(0xFF222222), Color(0xFFDDDDDD)),
        GROUP_KEY_PERIODIC to MaaTone(Color(0xFF333333), Color(0xFFCCCCCC)),
        GROUP_KEY_GATHERING to MaaTone(Color(0xFF3A3A3A), Color(0xFFC5C5C5)),
        GROUP_KEY_CRAFTING to MaaTone(Color(0xFF3F3F3F), Color(0xFFC0C0C0)),
        GROUP_KEY_MAPPING to MaaTone(Color(0xFF444444), Color(0xFFBBBBBB)),
        GROUP_KEY_UNGROUPED to MaaTone(Color(0xFF555555), Color(0xFFAAAAAA)),
    )

    private fun sampleTask(id: String, name: String, enabled: Boolean = true): ResolvedConfiguredTask =
        ResolvedConfiguredTask(
            instanceId = id,
            taskName = name,
            label = name,
            description = null,
            enabled = enabled,
            applicable = true,
            missingDefinition = false,
            unavailableReason = null,
            options = emptyList(),
        )

    private fun sampleCatalogItem(name: String): TaskCatalogItem =
        TaskCatalogItem(
            taskName = name,
            label = name,
            description = null,
            applicable = true,
            unavailableReason = null,
            defaultChecked = true,
        )

    @Test
    fun `resolveTaskGroupLookup maps all tasks including named groups, map fallback, and ungrouped`() {
        val catalog = listOf(
            TaskCatalogGroup(
                groupName = "ungrouped",
                label = "",
                tasks = listOf(sampleCatalogItem("LaunchGame")),
                isUngrouped = true,
            ),
            TaskCatalogGroup(
                groupName = GROUP_KEY_GAME_CONTROL,
                label = "Launch & Exit",
                tasks = listOf(sampleCatalogItem("LaunchGame")),
            ),
            TaskCatalogGroup(
                groupName = GROUP_KEY_ROUTINE,
                label = "",
                tasks = listOf(sampleCatalogItem("DailyCheckIn")),
            ),
        )
        val tasks = listOf(
            sampleTask("t1", "LaunchGame"),
            sampleTask("t2", "DailyCheckIn", enabled = false),
            sampleTask("t3", "PetitAutoWoodcutting"),
            sampleTask("t4", "CustomOrphanTask"),
            sampleTask("t5", "PetitIslandMapUpdate"),
            sampleTask("t6", "PetitAutoFlowerPicking"),
        )

        val lookup = resolveTaskGroupLookup(
            catalog = catalog,
            tasks = tasks,
            defaultLabels = defaultLabels,
            toneForGroup = { key, _ -> toneByKey[key] ?: MaaTone(Color.Black, Color.White) },
        )

        assertEquals(tasks.size, lookup.size)
        // Named catalog group overrides earlier ungrouped catalog entry
        assertEquals(GROUP_KEY_GAME_CONTROL, lookup.getValue("LaunchGame").key)
        assertEquals("Launch & Exit", lookup.getValue("LaunchGame").label)
        assertFalse(lookup.getValue("LaunchGame").isUngrouped)

        // Blank catalog label falls back to localized default label
        assertEquals(GROUP_KEY_ROUTINE, lookup.getValue("DailyCheckIn").key)
        assertEquals("Daily Routine", lookup.getValue("DailyCheckIn").label)

        // Map editor tasks fall back to mapping group; white-line gathering tasks fall back to gathering group
        assertEquals(GROUP_KEY_MAPPING, lookup.getValue("PetitIslandMapUpdate").key)
        assertEquals(GROUP_KEY_GATHERING, lookup.getValue("PetitAutoWoodcutting").key)
        assertEquals(GROUP_KEY_GATHERING, lookup.getValue("PetitAutoFlowerPicking").key)
        assertFalse("PetitAutoWoodcutting" in MAP_EDITOR_TASK_NAMES)
        assertEquals("Mapping & Tools", lookup.getValue("PetitIslandMapUpdate").label)
        assertEquals("Auto Gathering", lookup.getValue("PetitAutoWoodcutting").label)
        assertEquals("Auto Gathering", lookup.getValue("PetitAutoFlowerPicking").label)
        assertFalse(lookup.getValue("PetitAutoWoodcutting").isUngrouped)

        // Unknown tasks fall back to ungrouped metadata
        assertEquals(GROUP_KEY_UNGROUPED, lookup.getValue("CustomOrphanTask").key)
        assertEquals("Ungrouped", lookup.getValue("CustomOrphanTask").label)
        assertTrue(lookup.getValue("CustomOrphanTask").isUngrouped)
    }

    @Test
    fun `task workspace omits removed quick preset and category filter bars while keeping config sheet`() {
        val workspaceSrc = readTaskUiSource("TaskWorkspace.kt")
        val stripsSrc = readTaskUiSource("TaskZeroTutorialStrips.kt")
        val componentsSrc = readTaskUiSource("TasksContentComponents.kt")
        val configSheetSrc = readTaskUiSource("ConfigurationSheet.kt")

        val removedSymbols = listOf(
            "QuickScenarioPresetStrip",
            "TaskCategoryFilterBar",
            "TaskGroupSectionHeader",
            "TaskCategoryChipItem",
        )
        for (symbol in removedSymbols) {
            assertFalse("Removed symbol $symbol must not appear in TaskWorkspace.kt", workspaceSrc.contains(symbol))
            assertFalse("Removed symbol $symbol must not appear in TaskZeroTutorialStrips.kt", stripsSrc.contains(symbol))
            assertFalse("Removed symbol $symbol must not appear in TasksContentComponents.kt", componentsSrc.contains(symbol))
        }

        // Core task page controls and configuration/preset sheet entry must stay intact
        assertTrue(workspaceSrc.contains("ConfigurationSelectorRow("))
        assertTrue(workspaceSrc.contains("ConfigurationSheet("))
        assertTrue(workspaceSrc.contains("SilentReadinessAndThermalStrip("))
        assertTrue(workspaceSrc.contains("LiveProgressStrip("))
        assertTrue(workspaceSrc.contains("TaskList("))
        assertTrue(configSheetSrc.contains("R.string.config_create_from_template"))
    }

    private fun readTaskUiSource(fileName: String): String =
        File("src/main/java/com/aliothmoon/maafw/ui/tasks/$fileName").readText(Charsets.UTF_8)
}
