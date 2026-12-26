package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.VirtualDisplayStatus
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.isResource
import com.aliothmoon.maafw.i18n.uiTextFormatted
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DisplayHazardsTest {

    private val plan = RunPlan(
        projectName = "demo",
        projectVersion = "1",
        controller = ControllerDefinition(),
        resource = ResourceDefinition("官服", listOf("./base")),
        runConfigurationId = RunConfigurationId("c1"),
        tasks = emptyList(),
    )

    private class RecordingRunJournal : RunJournal {
        val notes = mutableListOf<Pair<RunNote, UiText>>()
        val displaySummaries = mutableListOf<DisplaySnapshotSummary>()

        override suspend fun begin(plan: RunPlan, executionId: String) = Unit
        override suspend fun end(executionId: String, reason: RunEndReason) = Unit
        override fun note(executionId: String, level: RunNote, text: UiText) {
            notes += level to text
        }
        override fun updateDisplaySummary(summary: DisplaySnapshotSummary) {
            displaySummaries += summary
        }
    }

    private fun context(
        runMode: RunMode = RunMode.BACKGROUND,
        acknowledged: Set<ConfirmToken> = emptySet(),
        journal: RunJournal = DiscardingRunJournal,
    ) = RunContext(RunTrigger.Manual, runMode, plan, acknowledged, journal = journal)

    private val both = DisplayHazards(smartResolution = true, eyeProtectionSource = "xiaomi:screen_paper_mode_enabled")

    private fun precheck(hazards: DisplayHazards) = DisplayHazardPrecheck { hazards }

    // ── 检查 ─────────────────────────────────────────────────────────

    @Test
    fun `nothing on passes`() = runTest {
        assertEquals(Verdict.Pass, precheck(DisplayHazards()).evaluate(context()))
    }

    @Test
    fun `smart resolution is asked first and only in background mode`() = runTest {
        val background = precheck(both).evaluate(context())
        assertTrue(background is Verdict.NeedsConfirmation)
        background as Verdict.NeedsConfirmation
        assertEquals(DisplayHazardPrecheck.SMART_RESOLUTION, background.token)
        assertTrue(background.prompt.isResource(R.string.precheck_smart_resolution_enabled))
        // 只是提醒：定时与悬浮窗照跑
        assertTrue(background.advisory)

        val foreground = precheck(both).evaluate(context(RunMode.FOREGROUND))
        assertEquals(DisplayHazardPrecheck.EYE_PROTECTION, (foreground as Verdict.NeedsConfirmation).token)
    }

    /** 点了没反应最难查，排在最前；只是提醒，定时照跑 */
    @Test
    fun `restricted adb input is asked before display settings`() = runTest {
        val verdict = precheck(both.copy(adbInputRestricted = true)).evaluate(context())

        verdict as Verdict.NeedsConfirmation
        assertEquals(DisplayHazardPrecheck.ADB_INPUT, verdict.token)
        assertTrue(verdict.prompt.isResource(R.string.precheck_adb_input_restricted))
        assertTrue(verdict.advisory)
    }

    @Test
    fun `eye protection is still asked after smart resolution is acknowledged`() = runTest {
        val verdict = precheck(both).evaluate(context(acknowledged = setOf(DisplayHazardPrecheck.SMART_RESOLUTION)))

        assertEquals(DisplayHazardPrecheck.EYE_PROTECTION, (verdict as Verdict.NeedsConfirmation).token)
        assertTrue(verdict.prompt.isResource(R.string.precheck_eye_protection_enabled))
    }

    @Test
    fun `both acknowledged passes without probing`() = runTest {
        var reads = 0
        val check = DisplayHazardPrecheck {
            reads++
            both
        }
        val acked = setOf(
            DisplayHazardPrecheck.ADB_INPUT,
            DisplayHazardPrecheck.SMART_RESOLUTION,
            DisplayHazardPrecheck.EYE_PROTECTION,
        )

        assertEquals(Verdict.Pass, check.evaluate(context(acknowledged = acked)))
        assertEquals(0, reads)
    }

    // ── 运行日志 ─────────────────────────────────────────────────────

    @Test
    fun `notice hook warns about every hazard that is on`() = runTest {
        val journal = RecordingRunJournal()

        val result = DisplayHazardNoticeHook({ both }, journal).engage(context(journal = journal))

        assertTrue(result is EngageResult.Engaged)
        assertEquals(listOf(RunNote.Warning, RunNote.Warning), journal.notes.map { it.first })
        assertTrue(journal.notes[0].second.isResource(R.string.run_log_smart_resolution_enabled))
        assertTrue(
            journal.notes[1].second.isResource(
                R.string.run_log_eye_protection_enabled,
                uiTextFormatted("xiaomi:screen_paper_mode_enabled"),
            ),
        )
    }

    @Test
    fun `notice hook warns about restricted adb input first`() = runTest {
        val journal = RecordingRunJournal()

        val result = DisplayHazardNoticeHook({ DisplayHazards(adbInputRestricted = true) }, journal)
            .engage(context(RunMode.FOREGROUND, journal = journal))

        assertTrue(result is EngageResult.Engaged)
        assertEquals(1, journal.notes.size)
        assertTrue(journal.notes[0].second.isResource(R.string.run_log_adb_input_restricted))
    }

    /** 兼容档只会出现在后台虚拟屏上；前台模式没有虚拟屏，旧屏的档位不该记进这一轮 */
    @Test
    fun `notice hook warns about a compat virtual display only in background mode`() = runTest {
        val journal = RecordingRunJournal()
        val hook = DisplayHazardNoticeHook({ DisplayHazards(virtualDisplayCompat = true) }, journal)

        hook.engage(context(RunMode.BACKGROUND, journal = journal))
        assertTrue(journal.notes.single().second.isResource(R.string.run_log_virtual_display_compat))

        journal.notes.clear()
        assertTrue(hook.engage(context(RunMode.FOREGROUND, journal = journal)) is EngageResult.Skipped)
        assertTrue(journal.notes.isEmpty())
    }

    @Test
    fun `notice hook warns when full-tier virtual display lands in group 0 on Android 13+`() = runTest {
        val journal = RecordingRunJournal()
        val group0Status = VirtualDisplayStatus(displayId = 2, flagTier = 0, displayGroupId = 0)
        val hookApi33 = DisplayHazardNoticeHook(
            probe = { DisplayHazards() },
            journal = journal,
            virtualDisplayStatus = { group0Status },
            sdkInt = { AndroidVersions.API_33_ANDROID_13 },
        )

        assertTrue(hookApi33.engage(context(RunMode.BACKGROUND, journal = journal)) is EngageResult.Engaged)
        assertEquals(1, journal.notes.size)
        assertTrue(journal.notes.single().second.isResource(R.string.run_log_virtual_display_group0))

        // API 32 及以下没有 OWN_DISPLAY_GROUP，落入组 0 是正常态不告警
        journal.notes.clear()
        val hookApi32 = DisplayHazardNoticeHook(
            probe = { DisplayHazards() },
            journal = journal,
            virtualDisplayStatus = { group0Status },
            sdkInt = { AndroidVersions.API_32_ANDROID_12L },
        )
        assertTrue(hookApi32.engage(context(RunMode.BACKGROUND, journal = journal)) is EngageResult.Skipped)
        assertTrue(journal.notes.isEmpty())

        // 独立显示组不告警
        val hookOwnGroup = DisplayHazardNoticeHook(
            probe = { DisplayHazards() },
            journal = journal,
            virtualDisplayStatus = { VirtualDisplayStatus(displayId = 2, flagTier = 0, displayGroupId = 2) },
            sdkInt = { AndroidVersions.API_34_ANDROID_14 },
        )
        assertTrue(hookOwnGroup.engage(context(RunMode.BACKGROUND, journal = journal)) is EngageResult.Skipped)
        assertTrue(journal.notes.isEmpty())
    }

    @Test
    fun `notice hook ignores smart resolution in foreground mode`() = runTest {
        val journal = RecordingRunJournal()
        val hook = DisplayHazardNoticeHook({ DisplayHazards(smartResolution = true) }, journal)

        val result = hook.engage(context(RunMode.FOREGROUND, journal = journal))

        assertTrue(result is EngageResult.Skipped)
        assertEquals(emptyList<Pair<RunNote, UiText>>(), journal.notes)
    }

    @Test
    fun `lockscreen compat risk flags tiergt0, silent groupId 0, or missing ALWAYS_UNLOCKED`() {
        // 未建屏不误报
        assertFalse(isVirtualDisplayCompatLockscreenRisk(flagTier = -1, displayGroupId = null, effectiveFlags = null, displayId = -1))
        assertFalse(isVirtualDisplayCompatLockscreenRisk(flagTier = 0, displayGroupId = 0, effectiveFlags = "[]", displayId = -1))

        // 完整权限（tier 0 + 独立显示组 + ALWAYS_UNLOCKED）安全
        assertFalse(
            isVirtualDisplayCompatLockscreenRisk(
                flagTier = 0,
                displayGroupId = 2,
                effectiveFlags = "[TRUSTED, OWN_DISPLAY_GROUP, ALWAYS_UNLOCKED, TOUCH_FEEDBACK_DISABLED]",
                displayId = 13,
            ),
        )

        // flagTier > 0 触发兼容档告警
        assertTrue(isVirtualDisplayCompatLockscreenRisk(flagTier = 1, displayGroupId = 2, effectiveFlags = "[TRUSTED, OWN_DISPLAY_GROUP, ALWAYS_UNLOCKED]", displayId = 13))
        // ROM 静默归入主屏组 groupId == 0 触发告警
        assertTrue(isVirtualDisplayCompatLockscreenRisk(flagTier = 0, displayGroupId = 0, effectiveFlags = "[TRUSTED, OWN_DISPLAY_GROUP, ALWAYS_UNLOCKED]", displayId = 13))
        // 缺少 ALWAYS_UNLOCKED 触发告警
        assertTrue(isVirtualDisplayCompatLockscreenRisk(flagTier = 0, displayGroupId = 2, effectiveFlags = "[TRUSTED, OWN_DISPLAY_GROUP, TOUCH_FEEDBACK_DISABLED]", displayId = 13))
    }

    @Test
    fun `parseDisplaySnapshotSummary and hooks persist flagTier groupId creationPath effectiveFlags across teardown`() = runTest {
        val infoJson = """
            {
              "displayId": 13,
              "displayGeneration": 2,
              "width": 1280,
              "height": 720,
              "dpi": 240,
              "actualWidth": 1280,
              "actualHeight": 720,
              "actualDpi": 240,
              "flagTier": 4,
              "displayGroupId": 0,
              "creationPath": "config_builder_60hz",
              "effectiveFlags": "[TOUCH_FEEDBACK_DISABLED]",
              "readyForBusinessInput": true,
              "producedFrameSeq": 42,
              "frameAgeMs": 18
            }
        """.trimIndent()
        val parsed = parseDisplaySnapshotSummary(virtualDisplayInfoJson = infoJson)!!
        assertEquals(13, parsed.displayId)
        assertEquals(4, parsed.flagTier)
        assertEquals(0, parsed.displayGroupId)
        assertEquals("config_builder_60hz", parsed.creationPath)
        assertEquals("[TOUCH_FEEDBACK_DISABLED]", parsed.effectiveFlags)

        // DisplayHazardNoticeHook 与 SessionLogHook 均调用 updateDisplaySummary
        val journal = RecordingRunJournal()
        val noticeHook = DisplayHazardNoticeHook(
            probe = { DisplayHazards(virtualDisplayCompat = true, virtualDisplaySummary = parsed) },
            journal = journal,
        )
        noticeHook.engage(context(RunMode.BACKGROUND, journal = journal))
        assertEquals(1, journal.displaySummaries.size)
        assertEquals(parsed, journal.displaySummaries.single())

        val sessionHook = SessionLogHook(journal) { parsed.copy(frameId = 99L) }
        val engaged = sessionHook.engage(context(RunMode.BACKGROUND, journal = journal)) as EngageResult.Engaged
        engaged.release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertEquals(2, journal.displaySummaries.size)
        assertEquals(99L, journal.displaySummaries.last().frameId)

        // 拆屏后（displayId == null）刷新摘要不得覆写掉建屏时落盘的 flagTier / displayGroupId / creationPath / effectiveFlags
        val agg = RunProgressAggregator("app-disp-summary")
        agg.beginRun("exec-disp-1", plannedTasks = listOf(PlannedTaskSpec("t1", "PetitStartApp", "Start")))
        agg.updateDisplaySummary(parsed)
        val afterTeardown = agg.updateDisplaySummary(
            DisplaySnapshotSummary(displayId = null, readyForBusinessInput = false, unknownReason = "no_active_virtual_display"),
        )
        assertEquals(4, afterTeardown.displaySummary?.flagTier)
        assertEquals(0, afterTeardown.displaySummary?.displayGroupId)
        assertEquals("config_builder_60hz", afterTeardown.displaySummary?.creationPath)
        assertEquals("[TOUCH_FEEDBACK_DISABLED]", afterTeardown.displaySummary?.effectiveFlags)
    }

    @Test
    fun `foreground mode never writes stale virtual display summary in notice or session hooks`() = runTest {
        val staleSummary = DisplaySnapshotSummary(
            displayId = 13,
            flagTier = 4,
            displayGroupId = 0,
            creationPath = "config_builder_60hz",
            effectiveFlags = "[TOUCH_FEEDBACK_DISABLED]",
        )
        val journal = RecordingRunJournal()
        val noticeHook = DisplayHazardNoticeHook(
            probe = { DisplayHazards(virtualDisplayCompat = true, virtualDisplaySummary = staleSummary) },
            journal = journal,
        )
        noticeHook.engage(context(RunMode.FOREGROUND, journal = journal))
        assertTrue("Foreground notice hook must not persist stale VD summary", journal.displaySummaries.isEmpty())

        var sessionProbeCalled = false
        val sessionHook = SessionLogHook(journal) {
            sessionProbeCalled = true
            staleSummary
        }
        val engaged = sessionHook.engage(context(RunMode.FOREGROUND, journal = journal)) as EngageResult.Engaged
        engaged.release(RunEndReason.Ran(ExecutionResult.Completed(emptyList())))
        assertFalse("Foreground session release must not query VD summary", sessionProbeCalled)
        assertTrue("Foreground session release must not persist stale VD summary", journal.displaySummaries.isEmpty())

        // 当虚拟屏已释放（displayId=-1、flagTier=-1 且不含残留 effectiveFlags）时解析结果必须为 null
        val idleInfo = """{"displayId":-1,"width":1280,"height":720,"dpi":240,"flagTier":-1,"mode":1,"displayGeneration":0}"""
        assertEquals(null, parseDisplaySnapshotSummary(virtualDisplayInfoJson = idleInfo))
    }

    @Test
    fun `untrusted downgraded tier1 group0 emits gentle focus hint while trusted own-group stays silent`() = runTest {
        val huaweiDowngraded = VirtualDisplayStatus(
            displayId = 2,
            usingVdm = false,
            flagTier = 1,
            displayGroupId = 0,
            hasOwnFocus = false,
            effTrusted = false,
        )
        assertTrue(huaweiDowngraded.isUntrustedOrSharedGroup)
        assertTrue(isUntrustedVirtualDisplayFocusRisk(huaweiDowngraded, summary = null))

        val journal = RecordingRunJournal()
        val hookDowngraded = DisplayHazardNoticeHook(
            probe = { DisplayHazards(virtualDisplayCompat = true) },
            journal = journal,
            virtualDisplayStatus = { huaweiDowngraded },
            sdkInt = { AndroidVersions.API_31_ANDROID_12 },
        )
        assertTrue(hookDowngraded.engage(context(RunMode.BACKGROUND, journal = journal)) is EngageResult.Engaged)
        assertTrue(
            "expected gentle untrusted focus hint in run log",
            journal.notes.any { it.second.isResource(R.string.run_log_virtual_display_untrusted_focus_hint) },
        )

        // 前台模式不提示
        journal.notes.clear()
        assertTrue(hookDowngraded.engage(context(RunMode.FOREGROUND, journal = journal)) is EngageResult.Skipped)
        assertTrue(journal.notes.isEmpty())

        // 高版本可信独立显示组（tier=0, effTrusted=true, group>0）严格不触发
        val trustedOwnGroup = VirtualDisplayStatus(
            displayId = 5,
            usingVdm = false,
            flagTier = 0,
            displayGroupId = 2,
            hasOwnFocus = true,
            effTrusted = true,
        )
        assertFalse(trustedOwnGroup.isUntrustedOrSharedGroup)
        assertFalse(isUntrustedVirtualDisplayFocusRisk(trustedOwnGroup, summary = null))

        val hookTrusted = DisplayHazardNoticeHook(
            probe = { DisplayHazards(virtualDisplayCompat = false) },
            journal = journal,
            virtualDisplayStatus = { trustedOwnGroup },
            sdkInt = { AndroidVersions.API_34_ANDROID_14 },
        )
        assertTrue(hookTrusted.engage(context(RunMode.BACKGROUND, journal = journal)) is EngageResult.Skipped)
        assertTrue(journal.notes.isEmpty())
    }
}
