package com.aliothmoon.maafw.ui.settings

import com.aliothmoon.maafw.runner.LogSeverityFilter

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.derivedStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.ui.Alignment
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.layout.layout
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.role
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.text.style.TextOverflow
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.settings.search.SearchCondition
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingSearchEntry
import com.aliothmoon.maafw.settings.search.SettingSearchIndex
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.theme.MaaMotion
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.ThemeStyle
import com.aliothmoon.maafw.theme.colorSchemeOf
import com.aliothmoon.maafw.theme.isPureBlackSurface
import com.aliothmoon.maafw.ui.components.TourAnchor
import com.aliothmoon.maafw.ui.components.tourAnchor
import com.aliothmoon.maafw.ui.settings.search.SettingSearchField
import com.aliothmoon.maafw.ui.settings.search.SettingSearchResults
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.widget.Toast
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.imePadding
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.core.net.toUri
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.diagnostics.HelpIndexDocument
import com.aliothmoon.maafw.diagnostics.HelpIndexRepository
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ThemeMode
import com.aliothmoon.maafw.domain.VirtualDisplayBackend
import com.aliothmoon.maafw.domain.labelRes
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaAnnouncementDialog
import com.aliothmoon.maafw.ui.components.MaaIndependentAndLicenseDialog
import com.aliothmoon.maafw.ui.components.MaaPromptDialog
import com.aliothmoon.maafw.ui.components.MaaTelemetryPrivacyDialog
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.pip.PipController
import androidx.compose.material3.Surface
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.Density
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.theme.UiScale
import com.aliothmoon.maafw.ui.components.maaVerticalScrollbar
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaValueSlider
import timber.log.Timber
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.Groups
import androidx.compose.material.icons.outlined.Notifications
import com.aliothmoon.maafw.theme.MaaIcons
import org.koin.compose.koinInject
import com.aliothmoon.maafw.ui.components.CardCollapse
import com.aliothmoon.maafw.ui.components.CardExpand
import com.aliothmoon.maafw.ui.components.LocalCardRowBleed
import com.aliothmoon.maafw.ui.components.MaaExpandChevron
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaSettingIcon
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingRow
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow
import com.aliothmoon.maafw.ui.components.MaaSettingsDividedColumn
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.components.PetitHelpCenterIconButton
import com.aliothmoon.maafw.ui.components.ThemeStylePicker
import com.aliothmoon.maafw.ui.components.cardRowClickable
import com.aliothmoon.maafw.ui.components.resolveHelpPiRoot
import com.aliothmoon.maafw.ui.components.themeStyleNameRes
import kotlinx.coroutines.withContext

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun SettingsScreen(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    settingsState: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
    // 二级页面与 SAF 都需要 Activity 宿主，导航与弹窗归 AppRoot 那一层
    onOpenRunLogArchive: () -> Unit,
    onOpenAppLog: () -> Unit,
    onOpenNotificationSettings: () -> Unit,
    onOpenWallpaper: () -> Unit,
    onOpenMcpSettings: () -> Unit,
    onOpenAiSettings: () -> Unit,
    onOpenOnnxBenchmark: () -> Unit = {},
    onOpenFishingStats: () -> Unit = {},
    onOpenFlowerWorkbench: () -> Unit = {},
    onOpenRecipeWorkbench: () -> Unit = {},
    onOpenRedeemCodes: () -> Unit = {},
    announcementUnreadCount: Int = 0,
    onOpenAnnouncements: () -> Unit = {},
    onOpenHelpCenter: () -> Unit = {},
    onStartQuickSetupWizard: () -> Unit = {},
    searchFocusRequest: Int = 0,
    onExportLogs: () -> Unit,
    onConfigBackup: (ConfigBackupAction) -> Unit,
    /** 点了某条搜索结果：发定位请求、按位置切页由 AppRoot 做，本页只管清掉输入 */
    onOpenSearchResult: (SettingSearchEntry) -> Unit,
    modifier: Modifier = Modifier,
) {
    var query by rememberSaveable { mutableStateOf("") }
    val searching by remember { derivedStateOf { query.isNotBlank() } }
    val focusManager = LocalFocusManager.current
    val searchFocusRequester = remember { FocusRequester() }
    val scrollState = rememberScrollState()
    var handledSearchFocusRequest by rememberSaveable { mutableIntStateOf(searchFocusRequest) }
    LaunchedEffect(searchFocusRequest) {
        if (searchFocusRequest != handledSearchFocusRequest) {
            handledSearchFocusRequest = searchFocusRequest
            scrollState.animateScrollTo(0)
            runCatching { searchFocusRequester.requestFocus() }
        }
    }
    // 横屏游戏模拟器（如 MuMu 1280x720 @ 160/240/320dpi 对应 720dp/480dp/360dp 横屏）垂直空间受限：
    // 横屏或高度 <=540dp 时一律让顶栏随列表滚走以释放 64dp 视口，并加大底部留白确保最末项越过底栏。
    val cfg = LocalConfiguration.current
    val compactHeight = cfg.screenHeightDp <= 540 || cfg.screenWidthDp > cfg.screenHeightDp
    @Composable
    fun SettingsTopBar() {
        TopAppBar(
            title = {
                Text(
                    text = stringResource(R.string.nav_settings),
                    style = MaterialTheme.typography.headlineMedium,
                    fontWeight = if (MaaTheme.style.isArcFlatLedger) null else FontWeight.SemiBold,
                )
            },
            actions = {
                PetitHelpCenterIconButton(onClick = onOpenHelpCenter)
            },
            windowInsets = WindowInsets(0, 0, 0, 0),
            colors = TopAppBarDefaults.topAppBarColors(
                containerColor = MaterialTheme.colorScheme.background,
                titleContentColor = MaterialTheme.colorScheme.onBackground,
                actionIconContentColor = MaterialTheme.colorScheme.primary,
            ),
        )
    }
    Column(modifier = modifier.fillMaxSize()) {
        if (!compactHeight) {
            SettingsTopBar()
        }
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .padding(
                    horizontal = MaaTheme.style.layout.pageHorizontalPadding,
                    vertical = MaaDesignTokens.Spacing.xs,
                )
                .tourAnchor(TourAnchor.SETTINGS_SEARCH),
        ) {
            SettingSearchField(
                query = query,
                onQueryChange = { query = it },
                modifier = Modifier.focusRequester(searchFocusRequester),
            )
        }
        // 搜索结果使用 LazyColumn，必须置于外层 verticalScroll 之外以获得有限高度约束
        Box(
            modifier = Modifier
                .weight(1f)
                .fillMaxWidth()
                .imePadding(),
        ) {
            if (searching) {
                SettingSearchResults(
                    entries = searchEntries(state),
                    query = query,
                    onClick = { entry ->
                        focusManager.clearFocus()
                        query = ""
                        onOpenSearchResult(entry)
                    },
                    modifier = Modifier
                        .fillMaxSize()
                        .padding(horizontal = MaaTheme.style.layout.pageHorizontalPadding),
                )
            }
            // 搜索时只是不量不摆，不移出组合：卡片折叠态与没提交的输入草稿都挂在组合里，移出去就丢了
            Column(
                modifier = Modifier
                    .fillMaxSize()
                    .layout { measurable, constraints ->
                        if (searching) return@layout layout(0, 0) {}
                        val placeable = measurable.measure(constraints)
                        layout(placeable.width, placeable.height) { placeable.place(0, 0) }
                    }
                    .maaVerticalScrollbar(scrollState)
                    .verticalScroll(scrollState)
                    .padding(
                        start = MaaTheme.style.layout.pageHorizontalPadding,
                        end = MaaTheme.style.layout.pageHorizontalPadding,
                        top = if (compactHeight) 0.dp else MaaDesignTokens.Spacing.xs,
                        bottom = MaaDesignTokens.Spacing.xxl + 88.dp,
                    ),
                verticalArrangement = Arrangement.spacedBy(MaaTheme.style.sectionSpacing),
            ) {
                if (compactHeight) {
                    SettingsTopBar()
                }
                // 0. 使用文档&引导（默认收起）
                UserGuideSection(
                    onOpenOfflineHelpCenter = onOpenHelpCenter,
                    onStartQuickSetupWizard = onStartQuickSetupWizard,
                )

                // 1. 运行与权限（默认展开：启动模式、后台模式分辨率、Root 保权、虚拟屏焦点增强、音量键紧急急停）
                RuntimeAndPermissionsSection(state, settingsState, onIntent, onSettingsIntent)

                // 2. 任务设置（默认展开：PI 全局/资源/控制器选项、单轮超时自动停止、单任务失败继续队列）
                TaskSettingsGroup(
                    state = state,
                    settingsState = settingsState,
                    onIntent = onIntent,
                    onSettingsIntent = onSettingsIntent,
                )

                // 3. 性能、预览与推理（默认收起）
                PerformanceAndInferenceSection(
                    state = state,
                    settingsState = settingsState,
                    onSettingsIntent = onSettingsIntent,
                    onOpenAiSettings = onOpenAiSettings,
                    onOpenOnnxBenchmark = onOpenOnnxBenchmark,
                )

                // 4. 实验性设置（默认收起）
                ExperimentalSettingsSection(
                    state = state,
                    settingsState = settingsState,
                    onSettingsIntent = onSettingsIntent,
                )

                // 5. 外观与通知提醒（默认展开）
                DisplaySection(
                    state = state,
                    settingsState = settingsState,
                    onIntent = onIntent,
                    onSettingsIntent = onSettingsIntent,
                    onOpenWallpaper = onOpenWallpaper,
                    onOpenNotificationSettings = onOpenNotificationSettings,
                )

                // 6. 实用工具（默认展开：收获统计、多账号统计、杂交种花工作台、菜谱工作台、在线兑换码）
                UtilityToolsSection(
                    settingsState = settingsState,
                    onSettingsIntent = onSettingsIntent,
                    onOpenFishingStats = onOpenFishingStats,
                    onOpenFlowerWorkbench = onOpenFlowerWorkbench,
                    onOpenRecipeWorkbench = onOpenRecipeWorkbench,
                    onOpenRedeemCodes = onOpenRedeemCodes,
                )

                // 7. 资源、配置与更新（默认展开：内置资源、应用自动更新、配置备份与恢复、重置全部默认配置）
                ResourcesConfigUpdateSection(
                    state = state,
                    settingsState = settingsState,
                    onIntent = onIntent,
                    onSettingsIntent = onSettingsIntent,
                    onConfigBackup = onConfigBackup,
                )

                // 8. 日志与诊断（默认收起）
                LogAndDiagnosticsSection(state, onIntent, onOpenRunLogArchive, onOpenAppLog, onExportLogs)

                // 9. 关于（默认展开）
                AboutSection(
                    state = state,
                    announcementUnreadCount = announcementUnreadCount,
                    onOpenAnnouncements = onOpenAnnouncements,
                )

                // 10. 开发者模式（默认收起）
                DeveloperModeSection(
                    state = state,
                    settingsState = settingsState,
                    onIntent = onIntent,
                    onSettingsIntent = onSettingsIntent,
                    onOpenMcpSettings = onOpenMcpSettings,
                )
            }
        }
    }
}

/** 主题、主题风格、页面缩放、背景、语言：都只改观感，合成一个分区（对齐 MaaMeow 的「显示设置」） */
@Composable
private fun DisplaySection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onOpenWallpaper: () -> Unit,
    onOpenNotificationSettings: () -> Unit,
) {
    MaaSettingsSection(
        title = stringResource(R.string.settings_section_display_notifications),
        revealToken = sectionRevealToken(SettingsSections.DISPLAY),
        initialExpanded = true,
    ) {
        SettingSearchTarget(SettingAnchors.THEME) {
            val modes = listOf(
                ThemeMode.System to stringResource(R.string.settings_follow_system),
                ThemeMode.Light to stringResource(R.string.settings_theme_light),
                ThemeMode.Dark to stringResource(R.string.settings_theme_dark),
                ThemeMode.PureDark to stringResource(R.string.settings_theme_pure_dark),
            )
            var themeExpanded by rememberSaveable { mutableStateOf(false) }
            val themeReveal = anchorRevealToken(SettingAnchors.THEME)
            LaunchedEffect(themeReveal) {
                if (themeReveal != null) themeExpanded = true
            }
            val currentThemeLabel = modes.firstOrNull { it.first == state.themeMode }?.second
                ?: stringResource(R.string.settings_follow_system)
            MaaExpandableSettingRow(
                title = stringResource(R.string.settings_theme),
                expanded = themeExpanded,
                onExpandedChange = { themeExpanded = it },
                icon = MaaIcons.Contrast,
                value = currentThemeLabel,
            ) {
                MaaSingleChoiceFlow(
                    options = modes,
                    selected = state.themeMode,
                    onSelect = { onIntent(SessionIntent.SetThemeMode(it)) },
                )
            }
        }
        SettingSearchTarget(SettingAnchors.THEME_STYLE) {
            ThemeStyleCardSetting(
                selected = state.themeStyle,
                themeMode = state.themeMode,
                customThemeConfig = state.customThemeConfig,
                onSelect = { onIntent(SessionIntent.SetThemeStyle(it)) },
                onCustomConfigChange = { onIntent(SessionIntent.SetCustomThemeConfig(it)) },
            )
        }
        SettingSearchTarget(SettingAnchors.UI_SCALE) {
            UiScaleSetting(
                stored = settingsState.uiScale,
                onCommit = { onSettingsIntent(SettingsIntent.SetUiScale(it)) },
            )
        }
        SettingSearchTarget(SettingAnchors.WALLPAPER) {
            MaaSettingNavRow(
                title = stringResource(R.string.wallpaper_title),
                icon = MaaIcons.Wallpaper,
                info = stringResource(R.string.wallpaper_desc),
                onClick = onOpenWallpaper,
            )
        }
        if (PipController.isSupported(LocalContext.current)) {
            SettingSearchTarget(SettingAnchors.PIP_ON_HOME) {
                MaaSettingSwitchRow(
                    title = stringResource(R.string.settings_pip_on_home),
                    icon = MaaIcons.PictureInPicture,
                    info = stringResource(R.string.settings_pip_on_home_desc),
                    checked = settingsState.pipOnHome,
                    onCheckedChange = { onSettingsIntent(SettingsIntent.SetPipOnHome(it)) },
                )
            }
        }
        SettingSearchTarget(SettingAnchors.NOTIFICATION_SETTINGS) {
            MaaSettingNavRow(
                title = stringResource(R.string.notification_settings_title),
                icon = MaaIcons.Notification,
                onClick = onOpenNotificationSettings,
            )
        }
        SettingSearchTarget(SettingAnchors.LANGUAGE) {
            LanguageChoiceDrawer(state, onIntent)
        }
    }
}

/**
 * 主题风格抽屉：默认收起并在行尾展示当前风格名，点开后展示双栏实时标本预览并一键切换。
 */
@Composable
private fun ThemeStyleCardSetting(
    selected: ThemeStyle,
    themeMode: ThemeMode,
    customThemeConfig: com.aliothmoon.maafw.theme.CustomThemeConfig,
    onSelect: (ThemeStyle) -> Unit,
    onCustomConfigChange: (com.aliothmoon.maafw.theme.CustomThemeConfig) -> Unit,
) {
    var expanded by rememberSaveable { mutableStateOf(false) }
    val revealToken = anchorRevealToken(SettingAnchors.THEME_STYLE)
    LaunchedEffect(revealToken) {
        if (revealToken != null) expanded = true
    }

    MaaExpandableSettingRow(
        title = stringResource(R.string.settings_theme_style),
        expanded = expanded,
        onExpandedChange = { expanded = it },
        icon = MaaIcons.Palette,
        info = stringResource(R.string.ui_style_picker_hint),
        value = stringResource(themeStyleNameRes(selected)),
        footerInset = false,
    ) {
        Column(
            modifier = Modifier.fillMaxWidth(),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            ThemeStylePicker(
                selected = selected,
                themeMode = themeMode,
                onSelect = onSelect,
                customThemeConfig = customThemeConfig,
            )
            androidx.compose.animation.AnimatedVisibility(visible = selected == ThemeStyle.CUSTOM) {
                com.aliothmoon.maafw.ui.components.CustomThemeEditor(
                    config = customThemeConfig,
                    themeMode = themeMode,
                    onConfigChange = onCustomConfigChange,
                )
            }
        }
    }
}

@Composable
private fun LanguageChoiceDrawer(state: SessionUiState, onIntent: (SessionIntent) -> Unit) {
    // 事实来源在平台侧 per-app locale（AppLocales），不进 UserConfiguration；
    // 切换后 Activity 重建，本处在新组合中重新读取，无需观察流
    // 语言名按惯例保持本族语原文，不随界面语言翻译
    val options = listOf<Pair<String?, String>>(
        null to stringResource(R.string.settings_follow_system),
        "zh-CN" to "简体中文",
        "en" to "English",
    )
    // 选中态用本地 state 立即回显：切到效果相同的档位（如 跟随系统(中文) ↔ 简体中文）
    // 不触发 Activity 重建，重新读 AppLocales 的时机不会到来
    var selectedTag by remember {
        mutableStateOf(
            when (val tag = AppLocales.currentTag()) {
                null -> null
                else -> if (tag.startsWith("zh")) "zh-CN" else "en"
            },
        )
    }
    var expanded by rememberSaveable { mutableStateOf(false) }
    val revealToken = anchorRevealToken(SettingAnchors.LANGUAGE)
    LaunchedEffect(revealToken) {
        if (revealToken != null) expanded = true
    }
    val currentLabel = options.firstOrNull { it.first == selectedTag }?.second
        ?: stringResource(R.string.settings_follow_system)

    MaaExpandableSettingRow(
        title = stringResource(R.string.settings_language),
        expanded = expanded,
        onExpandedChange = { expanded = it },
        icon = MaaIcons.Language,
        value = currentLabel,
    ) {
        MaaSingleChoiceFlow(
            options = options,
            selected = selectedTag,
            enabled = !state.configurationLocked,
            // 重复点选当前档位不发 Intent：避免无意义的 Activity 重建闪屏
            onSelect = { tag ->
                if (tag != selectedTag) {
                    selectedTag = tag
                    onIntent(SessionIntent.SetLanguage(tag))
                }
            },
        )
    }
}

@Composable
private fun LogAndDiagnosticsSection(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    onOpenRunLogArchive: () -> Unit,
    onOpenAppLog: () -> Unit,
    onExportLogs: () -> Unit,
) {
    var telemetryConsentVisible by remember { mutableStateOf(false) }
    var telemetryInfoVisible by remember { mutableStateOf(false) }
    // 同意后只弹一次；二次开启（开关直接拉）不重复打扰
    var telemetryThanksVisible by remember { mutableStateOf(false) }

    var verbosityExpanded by rememberSaveable { mutableStateOf(false) }
    val verbosityRevealToken = anchorRevealToken(SettingAnchors.LOG_DEBUG)
        ?: anchorRevealToken(SettingAnchors.LOG_INFO)
        ?: anchorRevealToken(SettingAnchors.LOG_WARN)
        ?: anchorRevealToken(SettingAnchors.SAVE_ON_ERROR)
    LaunchedEffect(verbosityRevealToken) {
        if (verbosityRevealToken != null) verbosityExpanded = true
    }

    val verbosityTags = buildList {
        if (state.runLogVisibility.debug) add(stringResource(R.string.settings_log_verbosity_tag_debug))
        if (state.runLogVisibility.info) add(stringResource(R.string.settings_log_verbosity_tag_info))
        if (state.runLogVisibility.warn) add(stringResource(R.string.settings_log_verbosity_tag_warn))
        if (state.saveOnError) add(stringResource(R.string.settings_log_verbosity_tag_image))
    }
    val verbositySummary = if (verbosityTags.isEmpty()) {
        stringResource(R.string.settings_log_verbosity_errors_only)
    } else {
        verbosityTags.joinToString(" · ")
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_log_diagnostics),
        revealToken = sectionRevealToken(SettingsSections.LOG),
        initialExpanded = false,
    ) {
        MaaExpandableSettingRow(
            title = stringResource(R.string.settings_log_verbosity_title),
            expanded = verbosityExpanded,
            onExpandedChange = { verbosityExpanded = it },
            icon = MaaIcons.Debug,
            info = stringResource(R.string.settings_log_verbosity_info),
            value = verbositySummary,
        ) {
            MaaSettingsDividedColumn(dividerInset = 0.dp) {
                SettingSearchTarget(SettingAnchors.LOG_DEBUG) {
                    MaaSettingSwitchRow(
                        title = stringResource(R.string.settings_log_debug),
                        info = stringResource(R.string.settings_log_debug_desc),
                        checked = state.runLogVisibility.debug,
                        onCheckedChange = { onIntent(SessionIntent.SetRunLogLevel(LogSeverityFilter.DEBUG, it)) },
                    )
                }
                SettingSearchTarget(SettingAnchors.LOG_INFO) {
                    MaaSettingSwitchRow(
                        title = stringResource(R.string.settings_log_info),
                        info = stringResource(R.string.settings_log_info_desc),
                        checked = state.runLogVisibility.info,
                        onCheckedChange = { onIntent(SessionIntent.SetRunLogLevel(LogSeverityFilter.INFO, it)) },
                    )
                }
                SettingSearchTarget(SettingAnchors.LOG_WARN) {
                    MaaSettingSwitchRow(
                        title = stringResource(R.string.settings_log_warn),
                        info = stringResource(R.string.settings_log_warn_desc),
                        checked = state.runLogVisibility.warn,
                        onCheckedChange = { onIntent(SessionIntent.SetRunLogLevel(LogSeverityFilter.WARN, it)) },
                    )
                }
                SettingSearchTarget(SettingAnchors.SAVE_ON_ERROR) {
                    MaaSettingSwitchRow(
                        title = stringResource(R.string.settings_save_on_error),
                        icon = MaaIcons.DebugImage,
                        info = stringResource(R.string.settings_save_on_error_desc),
                        checked = state.saveOnError,
                        onCheckedChange = { enabled -> onIntent(SessionIntent.SetSaveOnError(enabled)) },
                    )
                }
            }
        }
        SettingSearchTarget(SettingAnchors.RUN_LOG_ARCHIVE) {
            MaaSettingNavRow(
                title = stringResource(R.string.log_archive_title),
                icon = MaaIcons.History,
                info = stringResource(R.string.settings_log_archive_desc),
                onClick = onOpenRunLogArchive,
            )
        }
        SettingSearchTarget(SettingAnchors.APP_LOG) {
            MaaSettingNavRow(
                title = stringResource(R.string.app_log_title),
                icon = MaaIcons.Article,
                info = stringResource(R.string.settings_log_error_desc),
                onClick = onOpenAppLog,
            )
        }
        SettingSearchTarget(SettingAnchors.EXPORT_LOGS) {
            MaaSettingNavRow(
                title = stringResource(R.string.log_export_title),
                icon = MaaIcons.Share,
                info = stringResource(R.string.settings_log_export_desc),
                onClick = onExportLogs,
            )
        }
        SettingSearchTarget(SettingAnchors.TELEMETRY) {
            val attachScreenshots = state.telemetryAttachScreenshots
            var screenshotConsentVisible by remember { mutableStateOf(false) }
            Column {
                MaaSettingSwitchRow(
                    title = stringResource(R.string.settings_telemetry),
                    icon = MaaIcons.Telemetry,
                    description = if (state.telemetryDeclared) {
                        null
                    } else {
                        stringResource(R.string.settings_telemetry_unavailable_desc)
                    },
                    info = stringResource(R.string.settings_telemetry_desc),
                    checked = state.telemetryDeclared && state.telemetryEnabled,
                    enabled = state.telemetryDeclared,
                    onCheckedChange = { wantEnabled ->
                        if (!state.telemetryDeclared) return@MaaSettingSwitchRow
                        if (wantEnabled) {
                            // 从「关」切到「开」必须经知情同意弹窗确认后才真正开启并初始化 Sentry
                            telemetryConsentVisible = true
                        } else {
                            // 关闭主遥测开关时底层原子撤回二级优化开关并清理待传队列
                            onIntent(SessionIntent.SetTelemetryEnabled(false))
                        }
                    },
                )
                MaaSettingSwitchRow(
                    title = stringResource(R.string.settings_telemetry_attach_screenshots),
                    icon = MaaIcons.DebugImage,
                    description = if (state.telemetryDeclared && state.telemetryEnabled) {
                        null
                    } else {
                        stringResource(R.string.settings_telemetry_attach_screenshots_requires_main)
                    },
                    info = stringResource(R.string.settings_telemetry_attach_screenshots_desc),
                    checked = state.telemetryDeclared && state.telemetryEnabled && attachScreenshots,
                    enabled = state.telemetryDeclared && state.telemetryEnabled,
                    onCheckedChange = { wantAttach ->
                        if (!state.telemetryDeclared || !state.telemetryEnabled) return@MaaSettingSwitchRow
                        if (wantAttach) {
                            screenshotConsentVisible = true
                        } else {
                            onIntent(SessionIntent.SetTelemetryAttachScreenshots(false))
                        }
                    },
                )
                // 二级优化开关展开区域：仅展示本地脱敏缓存数量、一键导出 ZIP 与清空本地缓存（绝不设第二套采集开关）
                RuntimeCaptureCacheControls(
                    expanded = state.telemetryDeclared && state.telemetryEnabled && attachScreenshots,
                    refreshKey = Triple(state.telemetryEnabled, attachScreenshots, state.runner.phase),
                )
            }
            if (screenshotConsentVisible) {
                MaaTelemetryPrivacyDialog(
                    consentMode = true,
                    screenshotConsentMode = true,
                    telemetryDeclared = state.telemetryDeclared,
                    telemetryEnabled = state.telemetryEnabled,
                    attachScreenshotsEnabled = attachScreenshots,
                    onAgree = {
                        screenshotConsentVisible = false
                        onIntent(SessionIntent.SetTelemetryAttachScreenshots(true))
                    },
                    onDismiss = { screenshotConsentVisible = false },
                )
            }
        }
        MaaSettingNavRow(
            title = stringResource(R.string.settings_telemetry_privacy_entry),
            icon = MaaIcons.License,
            info = stringResource(R.string.settings_telemetry_privacy_entry_desc),
            onClick = { telemetryInfoVisible = true },
        )
    }

    if (telemetryConsentVisible) {
        MaaTelemetryPrivacyDialog(
            consentMode = true,
            telemetryDeclared = state.telemetryDeclared,
            telemetryEnabled = state.telemetryEnabled,
            onAgree = {
                telemetryConsentVisible = false
                telemetryThanksVisible = true
                onIntent(SessionIntent.SetTelemetryEnabled(true))
            },
            onDismiss = { telemetryConsentVisible = false },
        )
    }
    if (telemetryThanksVisible) {
        MaaPromptDialog(
            title = stringResource(R.string.telemetry_thanks_title),
            message = stringResource(R.string.telemetry_thanks_message),
            icon = MaaIcons.Telemetry,
            confirmText = stringResource(R.string.dialog_ok),
            onConfirm = { telemetryThanksVisible = false },
            onDismissRequest = { telemetryThanksVisible = false },
            dismissOnOutsideClick = false,
        )
    }
    if (telemetryInfoVisible) {
        MaaTelemetryPrivacyDialog(
            consentMode = false,
            telemetryDeclared = state.telemetryDeclared,
            telemetryEnabled = state.telemetryEnabled,
            attachScreenshotsEnabled = state.telemetryAttachScreenshots,
            onAgree = { telemetryInfoVisible = false },
            onDismiss = { telemetryInfoVisible = false },
        )
    }
}

/**
 * 运行与权限（默认展开）：
 * 启动模式、后台模式分辨率、Root 保权兼容、虚拟屏防降帧焦点增强、音量键紧急急停。
 */
@Composable
private fun RuntimeAndPermissionsSection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    val locked = state.configurationLocked
    MaaSettingsSection(
        title = stringResource(R.string.settings_section_runtime_permissions),
        revealToken = sectionRevealToken(SettingsSections.OTHER),
        initialExpanded = true,
    ) {
        SettingSearchTarget(SettingAnchors.BACKEND) {
            val selectedBackend = settingsState.remoteAccess.configuredBackend
            var backendExpanded by rememberSaveable { mutableStateOf(false) }
            val backendReveal = anchorRevealToken(SettingAnchors.BACKEND)
            LaunchedEffect(backendReveal) {
                if (backendReveal != null) backendExpanded = true
            }
            MaaExpandableSettingRow(
                title = stringResource(R.string.permission_backend),
                expanded = backendExpanded,
                onExpandedChange = { backendExpanded = it },
                icon = MaaIcons.Privileged,
                value = stringResource(selectedBackend.labelRes),
            ) {
                Column {
                    MaaSingleChoiceFlow(
                        options = RemoteBackend.entries.map { it to stringResource(it.labelRes) },
                        selected = selectedBackend,
                        enabled = !locked,
                        onSelect = { onSettingsIntent(SettingsIntent.SetBackend(it)) },
                    )
                    if (selectedBackend == RemoteBackend.ACCESSIBILITY) {
                        AccessibilityBackendFooter()
                    }
                }
            }
        }
        SettingSearchTarget(SettingAnchors.RESOLUTION) {
            var resExpanded by rememberSaveable { mutableStateOf(false) }
            val resReveal = anchorRevealToken(SettingAnchors.RESOLUTION)
            LaunchedEffect(resReveal) {
                if (resReveal != null) resExpanded = true
            }
            MaaExpandableSettingRow(
                title = stringResource(R.string.settings_resolution),
                expanded = resExpanded,
                onExpandedChange = { resExpanded = it },
                icon = MaaIcons.Resolution,
                value = stringResource(
                    R.string.settings_resolution_detail,
                    state.resolutionPreset.resolution.width,
                    state.resolutionPreset.resolution.height,
                    state.resolutionPreset.dpi,
                ),
            ) {
                MaaSingleChoiceFlow(
                    options = ResolutionPresets.available.map { it to it.label },
                    selected = state.resolutionPreset,
                    enabled = !locked,
                    onSelect = { onIntent(SessionIntent.SetResolutionPreset(it)) },
                )
            }
        }
        if (android.os.Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) {
            SettingSearchTarget(SettingAnchors.VIRTUAL_DISPLAY_BACKEND) {
                var vdExpanded by rememberSaveable { mutableStateOf(false) }
                val vdReveal = anchorRevealToken(SettingAnchors.VIRTUAL_DISPLAY_BACKEND)
                LaunchedEffect(vdReveal) {
                    if (vdReveal != null) vdExpanded = true
                }
                val selectedVdLabel = when (settingsState.virtualDisplayBackend) {
                    VirtualDisplayBackend.AUTO -> stringResource(R.string.settings_virtual_display_backend_auto)
                    VirtualDisplayBackend.LEGACY -> stringResource(R.string.settings_virtual_display_backend_legacy)
                    VirtualDisplayBackend.VDM -> stringResource(R.string.settings_virtual_display_backend_vdm)
                }
                MaaExpandableSettingRow(
                    title = stringResource(R.string.settings_virtual_display_backend_title),
                    expanded = vdExpanded,
                    onExpandedChange = { vdExpanded = it },
                    icon = MaaIcons.Resolution,
                    info = stringResource(R.string.settings_virtual_display_backend_desc),
                    value = selectedVdLabel,
                    enabled = true,
                ) {
                    MaaSingleChoiceFlow(
                        options = listOf(
                            VirtualDisplayBackend.AUTO to stringResource(R.string.settings_virtual_display_backend_auto),
                            VirtualDisplayBackend.LEGACY to stringResource(R.string.settings_virtual_display_backend_legacy),
                            VirtualDisplayBackend.VDM to stringResource(R.string.settings_virtual_display_backend_vdm),
                        ),
                        selected = settingsState.virtualDisplayBackend,
                        enabled = !locked,
                        onSelect = { onSettingsIntent(SettingsIntent.SetVirtualDisplayBackend(it)) },
                    )
                }
            }
        }
        SettingSearchTarget(SettingAnchors.PRESERVE_ROOT_PRIVILEGE) {
            val isRootBackend = settingsState.remoteAccess.configuredBackend == RemoteBackend.ROOT
            MaaSettingSwitchRow(
                title = stringResource(R.string.settings_preserve_root_privilege),
                icon = MaaIcons.Privileged,
                description = if (isRootBackend) {
                    null
                } else {
                    stringResource(R.string.settings_preserve_root_privilege_requires_root)
                },
                info = stringResource(R.string.settings_preserve_root_privilege_desc),
                checked = settingsState.preserveRootPrivilege,
                enabled = !locked && isRootBackend,
                onCheckedChange = { onSettingsIntent(SettingsIntent.SetPreserveRootPrivilege(it)) },
            )
        }
        SettingSearchTarget(SettingAnchors.VIRTUAL_DISPLAY_FOCUS_BOOST) {
            val isPrivilegedBackend = settingsState.remoteAccess.configuredBackend != RemoteBackend.ACCESSIBILITY
            MaaSettingSwitchRow(
                title = stringResource(R.string.settings_vd_focus_boost),
                icon = MaaIcons.Privileged,
                description = if (isPrivilegedBackend) {
                    null
                } else {
                    stringResource(R.string.settings_vd_focus_boost_requires_privileged)
                },
                info = stringResource(R.string.settings_vd_focus_boost_desc),
                checked = settingsState.virtualDisplayFocusBoost,
                enabled = !locked && isPrivilegedBackend,
                onCheckedChange = { onSettingsIntent(SettingsIntent.SetVirtualDisplayFocusBoost(it)) },
            )
        }
        SettingSearchTarget(SettingAnchors.VOLUME_ESTOP) {
            MaaSettingSwitchRow(
                title = stringResource(R.string.settings_volume_estop),
                icon = Icons.AutoMirrored.Outlined.ScreenShare,
                description = stringResource(R.string.settings_volume_estop_summary),
                checked = settingsState.volumeKeyEmergencyStop,
                onCheckedChange = { onSettingsIntent(SettingsIntent.SetVolumeKeyEmergencyStop(it)) },
            )
        }
    }
}

private fun Context.openLink(url: String) {
    val intent = Intent(Intent.ACTION_VIEW, url.toUri()).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
    runCatching { startActivity(intent) }
        .onFailure { Timber.w(it, "No activity handles the link %s", url) }
}

private const val APP_REPOSITORY_URL = "https://github.com/huanxin886/PetitMeow"
private const val ABOUT_QQ_GROUP_NUMBER = "152598498"

@Composable
private fun AboutSection(
    state: SessionUiState,
    announcementUnreadCount: Int = 0,
    onOpenAnnouncements: () -> Unit = {},
) {
    val context = LocalContext.current
    val metadata = state.projectMetadata
    var legalVisible by remember { mutableStateOf(false) }
    var welcomeVisible by remember { mutableStateOf(false) }
    val contributorsRepository: ContributorsRepository = koinInject()
    var contributorsVisible by remember { mutableStateOf(false) }
    var contributorsTotalCount by remember { mutableStateOf<Int?>(null) }
    LaunchedEffect(contributorsRepository) {
        contributorsTotalCount = contributorsRepository.loadOfflineSnapshot()?.payload?.stats?.total
    }
    val appLabel = remember(context) {
        context.applicationInfo.loadLabel(context.packageManager).toString()
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_about),
        revealToken = sectionRevealToken(SettingsSections.ABOUT),
        initialExpanded = true,
    ) {
        SettingSearchTarget(SettingAnchors.ABOUT) {
            AboutHeader(name = appLabel, icon = metadata.icon, description = metadata.description)
        }
        MaaSettingRow(
            title = stringResource(R.string.settings_about_latest_announcements),
            icon = Icons.Outlined.Notifications,
            onClick = onOpenAnnouncements,
            trailing = {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                ) {
                    if (announcementUnreadCount > 0) {
                        Box(
                            modifier = Modifier
                                .size(MaaDesignTokens.IconSize.dotMd)
                                .clip(CircleShape)
                                .background(MaterialTheme.colorScheme.error),
                        )
                    }
                    Icon(
                        imageVector = MaaIcons.KeyboardArrowRight,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                    )
                }
            },
        )
        if (metadata.welcome.isNotEmpty()) {
            MaaSettingNavRow(
                title = stringResource(R.string.settings_about_welcome),
                icon = MaaIcons.Announcement,
                onClick = { welcomeVisible = true },
            )
        }
        MaaSettingRow(
            title = stringResource(R.string.settings_about_qq_group),
            icon = MaaIcons.Contact,
            onClick = {
                val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager
                clipboard?.setPrimaryClip(ClipData.newPlainText("qq_group", ABOUT_QQ_GROUP_NUMBER))
                Toast.makeText(
                    context,
                    context.getString(R.string.settings_about_qq_group_copied, ABOUT_QQ_GROUP_NUMBER),
                    Toast.LENGTH_SHORT,
                ).show()
            },
            trailing = {
                Text(
                    text = ABOUT_QQ_GROUP_NUMBER,
                    style = MaterialTheme.typography.bodyMedium.copy(
                        fontFamily = FontFamily.Monospace,
                        fontWeight = FontWeight.Medium,
                    ),
                    color = MaterialTheme.colorScheme.primary,
                )
            },
        )
        MaaSettingNavRow(
            title = stringResource(R.string.settings_about_repository),
            icon = MaaIcons.Repository,
            onClick = { context.openLink(APP_REPOSITORY_URL) },
            external = true,
        )
        MaaSettingNavRow(
            title = stringResource(R.string.settings_about_contributors),
            icon = Icons.Outlined.Groups,
            description = contributorsTotalCount?.let { count ->
                stringResource(R.string.settings_about_contributors_desc_count, count)
            } ?: stringResource(R.string.settings_about_contributors_desc),
            onClick = { contributorsVisible = true },
        )
        MaaSettingNavRow(
            title = stringResource(R.string.settings_about_legal_title),
            icon = MaaIcons.License,
            onClick = { legalVisible = true },
        )
    }

    if (legalVisible) {
        MaaIndependentAndLicenseDialog(
            fallbackLicense = metadata.license,
            onDismiss = { legalVisible = false },
        )
    }
    // 主动查看：以居中悬浮公告窗展示当前正文，不读也不写「已看过」指纹
    if (welcomeVisible) {
        MaaAnnouncementDialog(
            title = stringResource(R.string.notice_dialog_announcement_title),
            bodies = metadata.welcome,
            showDontShowAgain = false,
            onDismiss = { welcomeVisible = false },
        )
    }
    if (contributorsVisible) {
        ContributorsDialog(
            repository = contributorsRepository,
            onSnapshotUpdated = { contributorsTotalCount = it },
            onDismiss = { contributorsVisible = false },
        )
    }
}

/**
 * 当下能搜到的条目：手写的 + 当前 PI 的选项 + 动态任务/参数/错码/工作台与离线场景指南
 *
 * 渲染条件与各卡片自己的判断同源（画中画、遥测、运行模式），否则点了定位不到
 */
@Composable
private fun searchEntries(state: SessionUiState): List<SettingSearchEntry> {
    val context = LocalContext.current
    val configuration = LocalConfiguration.current
    val pipSupported = PipController.isSupported(context)
    val isEnglish = remember(configuration) {
        AppLocales.currentProjectTag().equals("en", ignoreCase = true)
    }
    val helpIndex by produceState<HelpIndexDocument?>(initialValue = null, context, state.projectState) {
        value = withContext(MaaDispatchers.IO) {
            HelpIndexRepository.load(resolveHelpPiRoot(context))
        }
    }
    val projectDefinition = (state.projectState as? ProjectState.Ready)?.definition
    return remember(
        state.settingSections,
        state.globalOptions,
        state.resourceOptions,
        state.controllerOptions,
        state.telemetryDeclared,
        state.runMode,
        state.environment,
        pipSupported,
        projectDefinition,
        helpIndex,
        isEnglish,
    ) {
        val static = SettingSearchIndex.staticEntries.filter { entry ->
            when (entry.condition) {
                null -> true
                SearchCondition.PIP_SUPPORTED -> pipSupported
                SearchCondition.TELEMETRY_DECLARED -> state.telemetryDeclared
                SearchCondition.BACKGROUND_MODE -> state.runMode == RunMode.BACKGROUND
                SearchCondition.FOREGROUND_MODE -> state.runMode == RunMode.FOREGROUND
                SearchCondition.FOREGROUND_ALLOWED -> BuildConfig.MAFW_FOREGROUND_ALLOWED
                SearchCondition.CONTROLLER_CHOICE ->
                    (state.environment?.controllerCandidates?.size ?: 0) >= 2
                SearchCondition.VDM_SUPPORTED ->
                    android.os.Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14
            }
        }
        static + SettingSearchIndex.projectEntries(
            sections = state.settingSections,
            globalOptions = state.globalOptions,
            resourceOptions = state.resourceOptions,
            controllerOptions = state.controllerOptions,
        ) + SettingSearchIndex.dynamicEntries(
            project = projectDefinition,
            helpIndex = helpIndex,
            isEnglish = isEnglish,
        )
    }
}

/**
 * 页面缩放抽屉：默认收起并在行尾显示当前缩放值，展开后可拖动滑块实时预览或切回自动推荐。
 */
@Composable
private fun UiScaleSetting(stored: Int, onCommit: (Int) -> Unit) {
    val configuration = LocalConfiguration.current
    val density = LocalDensity.current
    val isAuto = stored == UiScale.AUTO
    val effective = UiScale.resolve(stored, configuration.smallestScreenWidthDp, density.fontScale)
    var dragging by remember { mutableStateOf<Int?>(null) }
    var expanded by rememberSaveable { mutableStateOf(false) }
    val revealToken = anchorRevealToken(SettingAnchors.UI_SCALE)
    LaunchedEffect(revealToken) {
        if (revealToken != null) expanded = true
    }
    val valueText = if (isAuto && dragging == null) {
        stringResource(R.string.settings_ui_scale_auto_value, effective)
    } else {
        "${dragging ?: effective}%"
    }
    MaaExpandableSettingRow(
        title = stringResource(R.string.settings_ui_scale),
        expanded = expanded,
        onExpandedChange = { expanded = it },
        icon = MaaIcons.FontSize,
        info = stringResource(R.string.settings_ui_scale_desc),
        value = valueText,
    ) {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
            MaaValueSlider(
                label = null,
                value = effective,
                range = UiScale.MIN..UiScale.MAX,
                onDrag = { dragging = it },
                onValueCommit = {
                    dragging = null
                    onCommit(it)
                },
            )
            val factor = (dragging ?: effective).toFloat() / effective
            CompositionLocalProvider(
                LocalDensity provides Density(density.density * factor, density.fontScale),
            ) {
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = MaterialTheme.shapes.small,
                    color = MaterialTheme.colorScheme.surfaceVariant,
                ) {
                    Text(
                        text = stringResource(R.string.settings_ui_scale_preview),
                        style = MaterialTheme.typography.bodyMedium,
                        modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                    )
                }
            }
            if (!isAuto) {
                MaaOutlinedButton(
                    onClick = { onCommit(UiScale.AUTO) },
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Text(stringResource(R.string.settings_ui_scale_use_auto))
                }
            }
        }
    }
}
