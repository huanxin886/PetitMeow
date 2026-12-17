package com.aliothmoon.maafw.ui.tasks

import org.junit.Assert.assertFalse
import org.junit.Test
import java.io.File

class TasksForegroundUiContractTest {

    @Test
    fun `virtual display preview removes migrate-to-primary button and low-fps migrate banner`() {
        val previewSrc = readTaskUiSource("TasksPreviewSection.kt")

        assertFalse(previewSrc.contains("MigrateToPrimaryPillButton"))
        assertFalse(previewSrc.contains("LowFpsPrimaryMigrateBanner"))
        assertFalse(previewSrc.contains("MigrateToPrimaryForManualPlay"))
    }

    @Test
    fun `task start buttons no longer grey out or hard-block foreground mode`() {
        val barSrc = readTaskUiSource("TasksRunnerBar.kt")
        val sheetSrc = readTaskUiSource("Sheets.kt")
        val workspaceSrc = readTaskUiSource("TaskWorkspace.kt")

        assertFalse(barSrc.contains("foregroundBlocked"))
        assertFalse(sheetSrc.contains("foregroundBlocked"))
        assertFalse(workspaceSrc.contains("foregroundBlocked"))
    }

    private fun readTaskUiSource(fileName: String): String {
        val candidates = listOf(
            File("src/main/java/com/aliothmoon/maafw/ui/tasks/$fileName"),
            File("app/src/main/java/com/aliothmoon/maafw/ui/tasks/$fileName"),
        )
        val file = candidates.firstOrNull { it.isFile }
            ?: error("Cannot locate $fileName from cwd=${File(".").absolutePath}")
        return file.readText()
    }
}
