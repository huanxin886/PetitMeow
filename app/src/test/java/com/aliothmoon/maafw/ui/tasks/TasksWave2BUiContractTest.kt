package com.aliothmoon.maafw.ui.tasks

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

/**
 * 守住 Wave 2B UI 契约：
 * - 任务页 16:9 实时预览支持折叠/展开，不引入 `BoxWithConstraints` 包裹 `movableContent`，且 PiP 资格校验包含展开态；
 * - 快捷操作面板支持双模式内置漆黑 OLED 屏保入口与自动开关；
 * - 在线兑换码路由接入全屏二级页 `RedeemCodesScreen`，`AppRoot` 承载应用内全屏漆黑屏保兜底层。
 */
class TasksWave2BUiContractTest {

    @Test
    fun `collapsible preview updates pipEligible without BoxWithConstraints`() {
        val tasksSrc = readSource("ui/tasks/TasksScreen.kt")
        val previewSrc = readSource("ui/tasks/TasksPreviewSection.kt")
        val controlsSrc = readSource("ui/tasks/TasksPreviewCollapseControls.kt")

        assertTrue(tasksSrc.contains("var previewExpanded by rememberSaveable { mutableStateOf(true) }"))
        assertTrue(tasksSrc.contains("previewExpanded &&"))
        assertTrue(tasksSrc.contains(".weight(if (previewExpanded) 7f else 1f)"))
        assertTrue(tasksSrc.contains("CollapsedPreviewBar("))
        assertTrue(previewSrc.contains("onCollapse: (() -> Unit)? = null"))
        assertTrue(previewSrc.contains("PreviewCollapsePill("))
        assertTrue(controlsSrc.contains("R.string.tasks_preview_collapse"))
        assertTrue(controlsSrc.contains("R.string.tasks_preview_expand"))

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
