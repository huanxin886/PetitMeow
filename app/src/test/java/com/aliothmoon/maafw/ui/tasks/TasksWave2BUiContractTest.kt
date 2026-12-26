package com.aliothmoon.maafw.ui.tasks

import com.aliothmoon.maafw.domain.TaskMaturityCounts
import com.aliothmoon.maafw.domain.TaskMaturityFilter
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * 守住 Wave 2B UI 契约：
 * - 任务页实时预览屏保持精简浮层（无收起胶囊、无左上角分辨率/模式说明、无右上角全屏按钮），不引入 `BoxWithConstraints` 包裹 `movableContent`，且保留 PiP 资格校验；
 * - 快捷操作面板支持双模式内置漆黑 OLED 屏保入口与自动开关；
 * - 在线兑换码路由接入全屏二级页 `RedeemCodesScreen`，`AppRoot` 承载应用内全屏漆黑屏保兜底层。
 */
class TasksWave2BUiContractTest {

    @Test
    fun `live preview omits removed overlays and keeps pipEligible without BoxWithConstraints`() {
        val tasksSrc = readSource("ui/tasks/TasksScreen.kt")
        val previewSrc = readSource("ui/tasks/TasksPreviewSection.kt")
        val controlsSrc = readSource("ui/tasks/TasksPreviewCollapseControls.kt")

        // 布局权重与 PiP 资格校验保留
        assertTrue(tasksSrc.contains("LivePreview("))
        assertTrue(tasksSrc.contains(".weight(3f)"))
        assertTrue(
            tasksSrc.contains(".weight(7f)") ||
                tasksSrc.contains(".weight(if (livePreviewDisabled) 1f else 7f)"),
        )
        assertTrue(tasksSrc.contains("val pipEligible = pipOnHome &&"))
        assertTrue(tasksSrc.contains("previewContent != null &&"))
        assertTrue(tasksSrc.contains("previewResolution != null &&"))
        assertTrue(tasksSrc.contains("previewSurfaceReady &&"))
        assertTrue(tasksSrc.contains("PipController.isSupported(context)"))

        // 预览屏浮层精简：移除收起预览、左上角分辨率/模式胶囊、右上角全屏按钮
        assertFalse(tasksSrc.contains("previewExpanded"))
        assertFalse(tasksSrc.contains("CollapsedPreviewBar"))
        assertFalse(tasksSrc.contains("onCollapse"))
        assertFalse(previewSrc.contains("PreviewCollapsePill"))
        assertFalse(previewSrc.contains("PreviewResolutionModeBadge"))
        assertFalse(previewSrc.contains("PreviewFullscreenIconButton"))
        assertFalse(previewSrc.contains("PreviewTopOverlayRow"))
        assertFalse(previewSrc.contains("LocalPreviewFpsTopOffset"))
        assertFalse(previewSrc.contains("onCollapse"))
        assertFalse(controlsSrc.contains("PreviewCollapsePill"))
        assertFalse(controlsSrc.contains("CollapsedPreviewBar"))
        assertTrue(controlsSrc.contains("LocalOpenRedeemCodes"))

        // 严守不引入 BoxWithConstraints 包裹 movableContent
        assertFalse("TasksScreen must not wrap movable preview in BoxWithConstraints", tasksSrc.contains("BoxWithConstraints("))
        assertFalse("TasksPreviewSection must not call BoxWithConstraints", previewSrc.contains("BoxWithConstraints("))
        assertFalse("TasksPreviewCollapseControls must not call BoxWithConstraints", controlsSrc.contains("BoxWithConstraints("))
    }

    @Test
    fun `quick options panel wires pure-black screensaver action and auto toggle for both modes`() {
        val barSrc = readSource("ui/tasks/TasksRunnerBar.kt")

        assertTrue(barSrc.contains("R.string.tasks_black_screensaver"))
        assertTrue(barSrc.contains("SessionIntent.ShowBlackScreensaver"))
        assertTrue(barSrc.contains("R.string.tasks_black_screensaver_auto"))
        assertTrue(barSrc.contains("state.blackScreensaverAutoEnabled"))
        assertTrue(barSrc.contains("SessionIntent.SetBlackScreensaverAutoEnabled(it)"))
        // 保留既有动作项
        assertTrue(barSrc.contains("SessionIntent.ShowScreenSaver"))
        assertTrue(barSrc.contains("SessionIntent.CloseTargetApp"))
        assertTrue(barSrc.contains("SessionIntent.ReloadProject"))
        assertTrue(barSrc.contains("SessionIntent.CaptureVirtualDisplay"))
    }

    @Test
    fun `redeem codes full-screen route and in-app black screensaver fallback are wired`() {
        val redeemSrc = readSource("ui/settings/RedeemCodesDialog.kt")
        val sheetsSrc = readSource("ui/tasks/Sheets.kt")
        val appRootSrc = readSource("ui/AppRoot.kt")

        assertTrue(redeemSrc.contains("fun RedeemCodesScreen("))
        assertTrue(redeemSrc.contains("Scaffold("))
        assertTrue(redeemSrc.contains("TopAppBar("))
        assertTrue(redeemSrc.contains("internal fun RedeemCodesDialog("))

        assertTrue(sheetsSrc.contains("onOpenRedeemCodes: (() -> Unit)? = null"))
        assertTrue(sheetsSrc.contains("LocalOpenRedeemCodes.current"))

        assertTrue(appRootSrc.contains("subPage(Routes.REDEEM_CODES)"))
        assertTrue(appRootSrc.contains("RedeemCodesScreen(onBack = { navController.popBackStack() })"))
        assertTrue(appRootSrc.contains("onOpenFlowerWorkbench = openFlowerWorkbench"))
        assertTrue(appRootSrc.contains("onOpenRedeemCodes = openRedeemCodes"))
        assertTrue(appRootSrc.contains("pureBlackScreensaverManager.inAppFallbackActive.collectAsStateWithLifecycle()"))
        assertTrue(appRootSrc.contains("PureBlackScreensaverContent("))
        assertTrue(appRootSrc.contains(".zIndex(999f)"))
        assertTrue(appRootSrc.contains("WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON"))
        assertTrue(appRootSrc.contains("PureBlackScreensaverManager.DIM_BRIGHTNESS"))
        assertTrue(appRootSrc.contains("WindowInsetsControllerCompat("))
        assertTrue(appRootSrc.contains("BackHandler(enabled = true)"))
    }

    @Test
    fun `tasks redesign keeps clean preview, three subtabs, quick tools grid, and logs tab`() {
        val tasksSrc = readSource("ui/tasks/TasksScreen.kt")
        val quickToolsSrc = readSource("ui/tasks/TasksQuickToolsTab.kt")
        val previewSrc = readSource("ui/tasks/TasksPreviewSection.kt")

        // 顶部实时预览区：点击画面进全屏、右上角仅留干净的状态胶囊、FPS 贴紧左上角
        assertTrue(previewSrc.contains("WatchdogStatusBadge("))
        assertTrue(previewSrc.contains(".align(Alignment.TopEnd)"))
        assertTrue(previewSrc.contains("contentAlignment = Alignment.TopStart"))
        assertTrue(previewSrc.contains(".padding(6.dp)"))
        assertTrue(previewSrc.contains("onClick = onEnterFullscreen"))
        assertFalse(previewSrc.contains("PreviewCollapsePill"))
        assertFalse(previewSrc.contains("PreviewResolutionModeBadge"))
        assertFalse(previewSrc.contains("PreviewFullscreenIconButton"))
        assertFalse(previewSrc.contains("Icons.Outlined.OpenInFull"))
        assertFalse(previewSrc.contains("R.string.tasks_preview_mode_virtual"))
        assertFalse(previewSrc.contains("R.string.tasks_preview_mode_foreground"))
        assertFalse(previewSrc.contains("R.string.tasks_preview_enter_fullscreen"))

        // 三页签条 + TasksScreen 回调与外置日志页签（移除冗余内嵌日志按钮与折叠小地图条）
        assertTrue(tasksSrc.contains("onOpenFishingStats: () -> Unit = {}"))
        assertTrue(tasksSrc.contains("onOpenFlowerWorkbench: () -> Unit = {}"))
        assertTrue(tasksSrc.contains("onOpenRecipeWorkbench: () -> Unit = {}"))
        assertTrue(tasksSrc.contains("TasksSubTabBar("))
        assertTrue(tasksSrc.contains("TasksQuickToolsTab("))
        assertTrue(tasksSrc.contains("showLogToggle = false"))
        assertTrue(tasksSrc.contains("RunLogPanel("))
        assertTrue(tasksSrc.contains("RunDiagnosticsSheet("))
        assertFalse(tasksSrc.contains("CompactMinimapShortcut"))

        // 快捷工具页签：三语键齐全、实时小地图与星布谷地专用工具响应式双列宫格（含菜谱工作台，无 AI 助手入口）
        assertTrue(quickToolsSrc.contains("R.string.tasks_subtab_queue"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_subtab_tools"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_subtab_logs"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_minimap_title"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_minimap_floating_toggle"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_open_map_editor"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_special_title"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_fishing_stats_title"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_flower_title"))
        assertTrue(quickToolsSrc.contains("R.string.recipe_workbench_tile_title"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_redeem_title"))
        assertTrue(quickToolsSrc.contains("R.string.tasks_tools_blueprint_title"))
        assertTrue(quickToolsSrc.contains("tools.chunked(2)"))
        assertTrue(quickToolsSrc.contains("Spacer(Modifier.weight(1f))"))
        assertFalse("Quick tools tab must not expose foreground AI assistant entry", quickToolsSrc.contains("aiAssistant"))
    }

    @Test
    fun `maturity filter bar hides zero experimental chip unless experimental enabled or selected`() {
        val noExperimental = TaskMaturityCounts(total = 5, stable = 4, newCount = 1, experimental = 0)
        assertEquals(
            listOf(TaskMaturityFilter.ALL, TaskMaturityFilter.STABLE, TaskMaturityFilter.NEW),
            visibleTaskMaturityFilters(noExperimental, experimentalTasksEnabled = false),
        )
        assertEquals(
            TaskMaturityFilter.entries,
            visibleTaskMaturityFilters(noExperimental, experimentalTasksEnabled = true),
        )
        assertEquals(
            TaskMaturityFilter.entries,
            visibleTaskMaturityFilters(
                noExperimental,
                experimentalTasksEnabled = false,
                selected = TaskMaturityFilter.EXPERIMENTAL,
            ),
        )
        val hasExperimental = TaskMaturityCounts(total = 6, stable = 4, newCount = 1, experimental = 1)
        assertEquals(
            TaskMaturityFilter.entries,
            visibleTaskMaturityFilters(hasExperimental, experimentalTasksEnabled = false),
        )
    }

    private fun readSource(relativePath: String): String {
        val candidates = listOf(
            File("src/main/java/com/aliothmoon/maafw/$relativePath"),
            File("app/src/main/java/com/aliothmoon/maafw/$relativePath"),
        )
        val file = candidates.firstOrNull { it.isFile }
            ?: error("Cannot locate $relativePath from cwd=${File(".").absolutePath}")
        return file.readText(Charsets.UTF_8)
    }
}
