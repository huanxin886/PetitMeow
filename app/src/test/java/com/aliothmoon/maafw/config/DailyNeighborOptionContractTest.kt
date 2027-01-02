package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.HotfixRuntimeCapabilities
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.runner.PetitTaskDependencyRegistry
import com.aliothmoon.maafw.ui.options.DAILY_NEIGHBOR_PLAN_OPTION
import com.aliothmoon.maafw.ui.options.DailyNeighborPlanCatalog
import com.aliothmoon.maafw.ui.options.DailyNeighborPlanEntry
import com.aliothmoon.maafw.ui.options.hasOptionHelpDialog
import com.aliothmoon.maafw.ui.options.optionHelpDialogSpec
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class DailyNeighborOptionContractTest {

    private fun resolveResourceDir(): File {
        val candidates = listOf(
            File("resource"),
            File("../resource"),
        )
        return candidates.firstOrNull { File(it, "interface.json").isFile }
            ?: error("无法定位仓库根目录下的 resource/interface.json")
    }

    @Test
    fun `daily neighbor plan catalog parses, canonicalizes aliases, toggles switches, and round-trips`() {
        assertEquals(12, DailyNeighborPlanCatalog.presets.size)
        assertTrue(DailyNeighborPlanCatalog.parse("").isEmpty())
        assertEquals("", DailyNeighborPlanCatalog.serialize(emptyList()))

        val parsed = DailyNeighborPlanCatalog.parse("云果:1:1,棉朵莉:0:1,伊佐奇:1:0,萨菲里:0:0,云果:0:0")
        assertEquals(
            listOf(
                DailyNeighborPlanEntry("云果", chat = true, gift = true),
                DailyNeighborPlanEntry("绵朵莉", chat = false, gift = true),
                DailyNeighborPlanEntry("伊佐奇", chat = true, gift = false),
                DailyNeighborPlanEntry("萨飞里", chat = false, gift = false),
            ),
            parsed,
        )
        assertEquals("云果:1:1,绵朵莉:0:1,伊佐奇:1:0,萨飞里:0:0", DailyNeighborPlanCatalog.serialize(parsed))

        val toggledOff = DailyNeighborPlanCatalog.toggleNeighbor(parsed, "云果")
        assertEquals(3, toggledOff.size)
        assertFalse(toggledOff.any { it.name == "云果" })

        val toggledOn = DailyNeighborPlanCatalog.toggleNeighbor(toggledOff, "蛮蛮")
        assertEquals(DailyNeighborPlanEntry("蛮蛮", chat = true, gift = true), toggledOn.last())

        val updated = DailyNeighborPlanCatalog.updateFlags(toggledOn, "蛮蛮", gift = false)
        assertEquals(DailyNeighborPlanEntry("蛮蛮", chat = true, gift = false), updated.last())
    }

    @Test
    fun `all 12 neighbor offline avatar png files exist under resource bundle`() {
        val resDir = resolveResourceDir()
        DailyNeighborPlanCatalog.presets.forEach { preset ->
            val avatarFile = File(resDir, preset.avatarPiPath)
            assertTrue(
                "Missing offline neighbor avatar for ${preset.name}: ${avatarFile.path}",
                avatarFile.isFile && avatarFile.length() > 1024L,
            )
        }
    }

    @Test
    fun `daily neighbor task, help dialog, hotfix allowlist and world dependency are wired cleanly`() {
        assertTrue(hasOptionHelpDialog(DAILY_NEIGHBOR_PLAN_OPTION))
        val helpSpec = checkNotNull(optionHelpDialogSpec(DAILY_NEIGHBOR_PLAN_OPTION))
        assertEquals(R.string.option_daily_neighbor_plan_help_title, helpSpec.titleRes)
        assertEquals(R.string.option_daily_neighbor_plan_help_cd, helpSpec.contentDescriptionRes)
        assertTrue("PetitDailyNeighbor" in HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS)
        val dep = PetitTaskDependencyRegistry.resolve("PetitDailyNeighbor")
        assertTrue(dep.requiresWorldReady)

        val resDir = resolveResourceDir()
        val loaded = ProjectLoader(DirectoryProjectSource(resDir)).load()
        assertTrue("Expected ProjectLoadResult.Ready, got $loaded", loaded is ProjectLoadResult.Ready)
        val def = (loaded as ProjectLoadResult.Ready).definition

        val task = checkNotNull(def.task("PetitDailyNeighbor")) { "PetitDailyNeighbor missing from interface.json" }
        assertEquals(
            listOf(
                "DailyNeighbor_Plan",
                "DailyNeighbor_PreferFavorite",
                "DailyNeighbor_GiftCategory",
                "DailyNeighbor_GiftItems",
                "DailyNeighbor_NavTimeout",
                "DailyNeighbor_AcceptRequests",
                "DailyNeighbor_UseSpecialAbility",
                "DailyNeighbor_InviteCompanion",
            ),
            task.optionNames,
        )
        val planOpt = checkNotNull(def.options["DailyNeighbor_Plan"])
        assertTrue(planOpt.description.orEmpty().contains("小卡片"))
        assertTrue(planOpt.description.orEmpty().contains("送礼"))
        assertTrue(planOpt.description.orEmpty().contains("聊天"))
    }
}
