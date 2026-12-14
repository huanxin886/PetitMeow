package com.aliothmoon.maafw.runner

import androidx.datastore.preferences.core.mutablePreferencesOf
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.settings.AppSettingsSchema
import com.aliothmoon.maafw.settings.AppSettingsSchema.toAppSettings
import com.aliothmoon.maafw.settings.FakeAppSettingsGateway
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class RunLogVisibilityTest {
    private val kinds = listOf(
        RunLogKind.Debug, RunLogKind.Info, RunLogKind.Warning, RunLogKind.Error, RunLogKind.Success,
    )
    private val entries = kinds.mapIndexed { index, kind ->
        RunLogEntry(index.toLong(), 100L, kind, uiTextFromFramework("row-$index"))
    }
    private val snapshot = RunLogSnapshot(entries.filter { it.isEssential }, entries)
    private val archive = kinds.map { RunSessionRecord.Line(100L, it, "archived") }

    @Test
    fun allEightMasksSurviveReloadAndOnlyChangeViews() {
        val originalExport = formatEntriesRedactedJsonl(snapshot.all)
        val archiveExport = formatSessionLinesRedactedJsonl(archive)
        for (mask in 0..7) {
            val levels = RunLogVisibility(mask and 1 != 0, mask and 2 != 0, mask and 4 != 0)
            val reloaded = RunLogVisibility.decode(levels.encode(), legacyDebug = !levels.debug)
            assertEquals(levels, reloaded)
            val expected = kinds.filterIndexed { i, _ -> i >= 3 || mask and (1 shl i) != 0 }
            for (progress in listOf(false, true)) {
                assertEquals(expected, snapshot.visibleLines(reloaded, progress).map { it.kind })
            }
            assertEquals(expected, archive.visibleHistory(reloaded).map { it.kind })
        }
        assertEquals(originalExport, formatEntriesRedactedJsonl(snapshot.all))
        assertEquals(archiveExport, formatSessionLinesRedactedJsonl(archive))
        assertEquals("DEBUG", Json.parseToJsonElement(originalExport.lineSequence().first()).jsonObject["level"]!!.jsonPrimitive.content)
        assertEquals(4, snapshot.progress.size)
    }

    @Test
    fun migrationAndUnknownDataStaySafe() {
        assertEquals(RunLogVisibility(false, true, true), RunLogVisibility.decode(null))
        assertEquals(RunLogVisibility(true, true, true), RunLogVisibility.decode("", legacyDebug = true))
        assertEquals(RunLogVisibility(), RunLogVisibility.decode("v1:1x0"))
        assertEquals(RunLogVisibility(), RunLogVisibility.decode("v2:000"))
        val old = listOf(
            RunSessionRecord.Line(10, RunLogKind.Info, "[DBG] old"),
            RunSessionRecord.Line(11, RunLogKind.Verbose, "old callback"),
            RunSessionRecord.Line(12, RunLogKind.Info, "[unknown] untouched"),
        )
        assertEquals(listOf(old.last()), old.visibleHistory(RunLogVisibility()))
        assertEquals(listOf("Debug", "Debug"), old.visibleHistory(RunLogVisibility(true, false, false)).map { it.kind.displayLabel })
        assertEquals("[DBG] old", old.first().text)
        assertEquals(RunLogKind.Info, old.first().kind)
        assertFalse(RunLogVisibility().debug)
    }

    @Test
    fun frameworkAndNativeBatchesPreserveSeverityAndMachineChannels() {
        val composer = RunLogComposer()
        val messages = listOf(
            "@@PETIT:DEBUG@@ detail", "@@PETIT:INFO@@ normal", "@@PETIT:WARN@@ warning",
            "@@PETIT:INFO@@ [DBG] legacy", "@@PETIT:ERR@@ [DBG] cannot downgrade",
        )
        val batch = RunnerEvent.AgentOutput(messages.joinToString("\n"), false)
        val rows = batch.splitUserFacing().mapIndexed { i, part ->
            composer.compose(part, i.toLong(), 1L, RunLogContext())!!
        }
        assertEquals(listOf("Debug", "Info", "Warn", "Debug", "Error"), rows.map { it.kind.displayLabel })
        assertEquals(listOf(0L, 3L), filterRunLogEntries(rows, RunLogFilterState(severity = LogSeverityFilter.DEBUG)).entries.map { it.id })
        assertEquals(2, filterRunLogEntries(rows, RunLogFilterState()).debugCount)
        assertNull(parseStructuredAgentLine("@@PETIT:UNKNOWN@@ leave raw"))
        assertNull(parseStructuredAgentLine("@@PETIT:METRIC@@ {}"))
        assertNull(parseStructuredAgentLine("@@PETIT:DEBUG@@bad"))
        assertNull(parseStructuredAgentLine("@@PETIT:WARN@@ "))
        assertEquals(RunLogKind.AgentError, composer.compose(RunnerEvent.AgentOutput(messages.first(), true), 1L, 2L, RunLogContext())!!.kind)
        fun kind(text: String) = composer.compose(RunnerEvent.Log(text), 2L, 3L, RunLogContext())!!.kind
        assertEquals(RunLogKind.Debug, kind("[Debug] trace"))
        assertEquals(RunLogKind.Info, kind("[INFO] message"))
        assertEquals(RunLogKind.Warning, kind("[warn] possible issue"))
        assertEquals(RunLogKind.Info, kind("[unknown] not lost"))
        assertEquals(RunLogKind.Info, kind("body [DBG] not a prefix"))
    }

    @Test
    fun generatedPreferenceSchemaReadsLegacyAndSavedValues() {
        val prefs = mutablePreferencesOf(AppSettingsSchema.debugMode to "true")
        val before = prefs.toAppSettings()
        assertEquals(RunLogVisibility(true, true, true), RunLogVisibility.decode(before.runLogLevels, before.debugMode.toBoolean()))
        prefs[AppSettingsSchema.runLogLevels] = RunLogVisibility(false, false, true).encode()
        val after = prefs.toAppSettings()
        assertEquals(RunLogVisibility(false, false, true), RunLogVisibility.decode(after.runLogLevels, after.debugMode.toBoolean()))
        assertEquals("true", after.debugMode)
    }

    @Test
    fun settingsCanChangeEachOptionWithoutEnablingCaptureOrMutingErrors() = runTest {
        val gateway = FakeAppSettingsGateway()
        gateway.setRunLogLevel(LogSeverityFilter.DEBUG, true)
        gateway.setRunLogLevel(LogSeverityFilter.INFO, false)
        gateway.setRunLogLevel(LogSeverityFilter.WARN, false)
        gateway.setRunLogLevel(LogSeverityFilter.ERROR, false)
        assertEquals(RunLogVisibility(true, false, false), gateway.runLogVisibility.value)
        assertTrue(gateway.runLogVisibility.value.allows(LogSeverityFilter.ERROR))
        assertFalse(gateway.debugMode.value)
        assertFalse(gateway.telemetryEnabled.value)
    }

    @Test
    fun hiddenInfoStillKeepsTaskCardsAndDuplicateLegacyRowsKeepTheirTaskIdentity() {
        val oldA = RunSessionRecord.Line(2, RunLogKind.Info, "[DBG] duplicate")
        val oldB = oldA.copy()
        val source = listOf(
            RunSessionRecord.Line(1, RunLogKind.Info, "Alpha", task = RunLogTaskMark(RunLogTaskEdge.Start, "Alpha")),
            oldA,
            RunSessionRecord.Line(3, RunLogKind.Success, "Alpha done", task = RunLogTaskMark(RunLogTaskEdge.Succeeded, "Alpha")),
            RunSessionRecord.Line(1, RunLogKind.Info, "Beta", task = RunLogTaskMark(RunLogTaskEdge.Start, "Beta")),
            oldB,
            RunSessionRecord.Line(4, RunLogKind.Warning, "Beta warning"),
        )
        val view = source.projectHistory(RunLogVisibility(debug = true, info = false, warn = false))
        val groups = projectRunLogGroups(view.source, view.visible)
        assertEquals(listOf("Alpha", "Beta"), groups.map { it.title })
        assertEquals(listOf("duplicate", "duplicate"), groups.flatMap { it.lines }.map { it.text })
        assertEquals(RunLogTaskEdge.Succeeded, groups.first().end?.task?.edge)
        val byOriginal = inferSessionLineTaskNames(source)
        val taskByLine = java.util.IdentityHashMap<RunSessionRecord.Line, String>()
        view.originalByDisplay.forEach { (shown, original) -> byOriginal[original]?.let { taskByLine[shown] = it } }
        val jsonl = formatSessionLinesRedactedJsonl(groups.flatMap { it.lines }, taskByLine = taskByLine)
        assertEquals(
            listOf("Alpha", "Beta"),
            jsonl.lineSequence().filter(String::isNotBlank).map {
                Json.parseToJsonElement(it).jsonObject["task"]!!.jsonPrimitive.content
            }.toList(),
        )
        assertEquals("[DBG] duplicate", oldA.text)
    }

    @Test
    fun mixedAgentBatchNeverPromotesMachineProtocolAndCanReprojectAllMasks() {
        val batch = listOf(
            "@@PETIT:INFO@@ received",
            "@@PETIT:OK@@ settled",
            "@@PETIT:WARN@@ warning",
            "@@PETIT:DEBUG@@ details",
            "@@PETIT:METRIC@@ secret JSON",
            "  @@PETIT:CONFIG_ACK@@ config",
            "@@PETIT:TASK_RESULT@@ result",
            "@@PETIT:RISK@@ inert",
            "@@PETIT:UNKNOWN@@ hidden",
        ).joinToString("\n")
        val state = LatestVisibleLog()
        RunnerEvent.AgentOutput(batch, false).statusLogLines().forEach { state.record(it.kind, it.text) }
        for (mask in 0..7) {
            val policy = RunLogVisibility(mask and 1 != 0, mask and 2 != 0, mask and 4 != 0)
            val expected = if (policy.debug) "details" else if (policy.warn) "warning" else "settled"
            assertEquals(expected, state.latest(policy))
        }
        RunnerEvent.AgentOutput("@@PETIT:ERR@@ stop", false).statusLogLines().forEach { state.record(it.kind, it.text) }
        assertEquals("stop", state.latest(RunLogVisibility(false, false, false)))
        assertTrue(RunnerEvent.AgentOutput(batch, true).statusLogLines().isEmpty())
    }

    @Test
    fun consoleFilterZeroMatchesDropsEmptyTaskGroupsWhileHiddenInfoKeepsCards() {
        val alphaStart = RunSessionRecord.Line(1, RunLogKind.Info, "Alpha", task = RunLogTaskMark(RunLogTaskEdge.Start, "Alpha"))
        val alphaInfo = RunSessionRecord.Line(2, RunLogKind.Info, "alpha routine")
        val alphaEnd = RunSessionRecord.Line(3, RunLogKind.Success, "Alpha done", task = RunLogTaskMark(RunLogTaskEdge.Succeeded, "Alpha"))
        val betaStart = RunSessionRecord.Line(4, RunLogKind.Info, "Beta", task = RunLogTaskMark(RunLogTaskEdge.Start, "Beta"))
        val betaWarn = RunSessionRecord.Line(5, RunLogKind.Warning, "beta needle warning")
        val source = listOf(alphaStart, alphaInfo, alphaEnd, betaStart, betaWarn)

        // 仅隐藏 Info 且无控制台筛选（keepEmptyTaskGroups = true）：保留任务头卡片不塌陷
        val hiddenInfoVisible = source.visibleHistory(RunLogVisibility(debug = false, info = false, warn = false))
        val cardsWithoutFilter = projectRunLogGroups(source, hiddenInfoVisible, keepEmptyTaskGroups = true)
        assertEquals(listOf("Alpha", "Beta"), cardsWithoutFilter.map { it.title })

        // 启用控制台筛选且 0 命中（keepEmptyTaskGroups = false）：清空所有空任务卡以露出空态与重置按钮
        val zeroMatches = filterSessionLogLines(source, RunLogFilterState(query = "no-such-keyword")).entries
        assertTrue(zeroMatches.isEmpty())
        assertTrue(projectRunLogGroups(source, zeroMatches, keepEmptyTaskGroups = false).isEmpty())

        // 启用控制台筛选局部命中 Beta 内行：仅保留 Beta，隐藏 0 命中的 Alpha
        val betaOnly = filterSessionLogLines(source, RunLogFilterState(query = "needle")).entries
        val betaGroups = projectRunLogGroups(source, betaOnly, keepEmptyTaskGroups = false)
        assertEquals(listOf("Beta"), betaGroups.map { it.title })
        assertEquals(listOf("beta needle warning"), betaGroups.single().lines.map { it.text })

        // 启用控制台筛选直接命中 Alpha 起点任务名：仅保留 Alpha 任务卡片
        val alphaTitleHit = filterSessionLogLines(source, RunLogFilterState(query = "Alpha")).entries
        val alphaGroups = projectRunLogGroups(source, alphaTitleHit, keepEmptyTaskGroups = false)
        assertEquals(listOf("Alpha"), alphaGroups.map { it.title })
    }
}
