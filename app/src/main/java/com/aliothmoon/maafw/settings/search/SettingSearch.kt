package com.aliothmoon.maafw.settings.search

import android.os.SystemClock
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.diagnostics.HelpIndexDocument
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionSectionState
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.casesOrEmpty
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromProject
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.ui.navigation.Routes
import com.aliothmoon.maafw.util.PinyinSearch
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.text.Normalizer
import java.util.Locale

/**
 * 统一搜索索引与匹配引擎（兼容原 SettingSearch 全部反射契约）
 *
 * - 静态设置条目：锚点手贴，由 `SettingSearchTest` 反射扫描保证「77 枚常量都有对应 `SettingSearchTarget`」；
 * - 动态业务条目：任务（63）、任务选项及全局条件子项（覆盖全部 436 项）、错误码（125）与工作台/离线场景指南
 *   均通过 [SettingSearchIndex.dynamicEntries] 运行时构建，绝不写入 [SettingAnchors] 常量或 [SettingSearchIndex.staticEntries]。
 */

/** 设置页可折叠分区的定位键；PI 分区的键由 [projectSection] 现拼 */
object SettingsSections {
    const val USER_GUIDE = "settings.user_guide"
    const val UPDATE = "settings.update"
    const val DISPLAY = "settings.display"
    const val DURATION = "settings.duration"
    const val NOTIFICATION = "settings.notification"
    const val LOG = "settings.log"
    const val TOOLS = "settings.tools"
    const val BACKUP = "settings.backup"
    const val PI = "settings.pi"
    const val MCP = "settings.mcp"
    const val AI = "settings.ai"
    const val EXPERIMENTAL = "settings.experimental"
    const val OTHER = "settings.other"
    const val ABOUT = "settings.about"

    const val PI_PREFIX = "pi."
    const val PI_GLOBAL = "${PI_PREFIX}global"
    const val PI_RESOURCE = "${PI_PREFIX}resource"
    const val PI_CONTROLLER = "${PI_PREFIX}controller"

    fun projectSection(sectionName: String) = "${PI_PREFIX}section.$sectionName"
}

/**
 * 手写条目的锚点；值只要全局唯一，契约测试按常量名去源码里找 `SettingSearchTarget(SettingAnchors.X`
 *
 * 严禁向本对象新增动态条目的 `const val` 常量；动态锚点一律通过下方工厂函数生成。
 */
object SettingAnchors {
    const val USER_GUIDE = "guide.user_guide"
    const val AUTO_CHECK_UPDATE = "update.auto_check"
    const val AUTO_DOWNLOAD_UPDATE = "update.auto_download"
    const val AUTO_FETCH_ANNOUNCEMENTS = "update.auto_fetch_announcements"
    const val THEME = "display.theme"
    const val THEME_STYLE = "display.theme_style"
    const val UI_SCALE = "display.ui_scale"
    const val WALLPAPER = "display.wallpaper"
    const val LANGUAGE = "display.language"
    const val DURATION_LIMIT = "duration.limit"
    const val CONTINUE_ON_FAILURE = "queue.continue_on_failure"
    const val SKIP_START_APP_WHEN_IN_WORLD = "queue.skip_start_app_when_in_world"
    const val AUTO_RELAUNCH_RECOVERY = "queue.auto_relaunch_recovery"
    const val AUTO_RELAUNCH_ON_UNEXPECTED_FAILURE = "queue.auto_relaunch_on_unexpected_failure"
    const val AUTO_RELAUNCH_RESET_ON_RECOVERY = "queue.auto_relaunch_reset_on_recovery"
    const val NOTIFICATION_SETTINGS = "notification.entry"
    const val LOG_DEBUG = "log.show_debug"
    const val LOG_INFO = "log.show_info"
    const val LOG_WARN = "log.show_warn"
    const val RUN_LOG_ARCHIVE = "log.archive"
    const val APP_LOG = "log.app"
    const val EXPORT_LOGS = "log.export"
    const val DEBUG_MODE = "log.debug"
    const val SAVE_ON_ERROR = "log.save_on_error"
    const val EXPORT_CONFIG = "backup.export"
    const val IMPORT_CONFIG = "backup.import"
    const val IMPORT_SHARE_CODE = "backup.share_code"
    const val RESET_ALL_DEFAULTS = "backup.reset_all_defaults"
    const val REINSTALL_PI = "pi.reinstall"
    const val MCP_SETTINGS = "mcp.entry"
    const val AI_SETTINGS = "ai.entry"
    const val DEVICE_CONFIG_CHECK = "ai.device_config_check"
    const val AI_INFERENCE_EP = "ai.inference_ep"
    const val AI_EXPERIMENTAL_MOBILE_MODELS = "ai.experimental_mobile_models"
    const val AI_INFERENCE_THREADS = "ai.inference_threads"
    const val AI_INFERENCE_PRECISION = "ai.inference_precision"
    const val ONNX_BENCHMARK = "ai.onnx_benchmark"
    const val EXPERIMENTAL_TASKS = "experimental.tasks"
    const val SHUTDOWN_AFTER_TASK = "experimental.shutdown_after_task"
    const val DISABLE_LIVE_PREVIEW = "experimental.disable_live_preview"
    const val FISH_DET_LUT = "experimental.fish_det_lut"
    const val FISHING_STATS = "petit.fishing_stats"
    const val MULTI_ACCOUNT_STATS = "tools.multi_account_stats"
    const val FLOWER_WORKBENCH = "tools.flower_workbench"
    const val RECIPE_WORKBENCH = "tools.recipe_workbench"
    const val REDEEM_CODES = "tools.redeem_codes"
    const val BACKEND = "other.backend"
    const val PRESERVE_ROOT_PRIVILEGE = "other.preserve_root_privilege"
    const val VIRTUAL_DISPLAY_FOCUS_BOOST = "other.virtual_display_focus_boost"
    const val RESOLUTION = "other.resolution"
    const val VIRTUAL_DISPLAY_BACKEND = "other.virtual_display_backend"
    const val VOLUME_ESTOP = "other.volume_estop"
    const val PREVIEW_SMOOTHNESS = "other.preview_smoothness"
    const val PIP_ON_HOME = "other.pip"
    const val TELEMETRY = "other.telemetry"
    const val ABOUT = "about.project"

    const val WALLPAPER_ENABLE = "wallpaper.enable"

    const val NOTIFY_LIVE_STYLE = "notify.live_style"
    const val NOTIFY_ENABLE = "notify.enable"
    const val NOTIFY_ON_COMPLETE = "notify.on_complete"
    const val NOTIFY_ON_ERROR = "notify.on_error"
    const val NOTIFY_ON_SERVICE_DIED = "notify.on_service_died"
    const val NOTIFY_ON_MANUAL_STOP = "notify.on_manual_stop"
    const val NOTIFY_PROGRESS = "notify.progress"
    const val NOTIFY_FISHING_SUMMARY = "notify.fishing_summary"
    const val NOTIFY_COMPACT_REPORT = "notify.compact_report"
    const val NOTIFY_LOG_DETAILS = "notify.log_details"
    const val NOTIFY_SCREENSHOT = "notify.screenshot"

    const val RUN_MODE = "home.run_mode"
    const val OVERLAY_MODE = "home.overlay_mode"
    const val PERMISSIONS = "home.permissions"
    const val FOREGROUND_RESOLUTION = "home.foreground_resolution"
    const val CONTROLLER = "home.controller"
    const val RESOURCE = "home.resource"

    const val SCREEN_SAVER = "tasks.screen_saver"
    const val CLOSE_APP_AFTER_TASK = "tasks.close_app"
    const val TOUCH_PREVIEW = "tasks.touch_preview"

    fun projectOption(scope: String, optionName: String) = "$scope.option.$optionName"

    fun taskDetail(taskName: String) = "task.$taskName"

    fun taskOption(taskName: String, optionName: String) = "task.$taskName.option.$optionName"

    fun errorCode(code: String) = "error.$code"

    fun workbenchGuide(topicId: String, isHelpScene: Boolean = false) =
        if (isHelpScene) "guide.scene.$topicId" else "guide.workbench.$topicId"
}

/** 统一搜索结果的五大分类（按 UI 折叠展示顺序声明） */
enum class SearchResultCategory {
    SETTINGS,
    TASKS,
    TASK_OPTIONS,
    ERROR_CODES,
    WORKBENCH_GUIDES,
}

/** 条目在哪；[path] 是结果下方那行面包屑 */
sealed interface SettingLocation {
    val path: List<UiText>

    /** 设置页的某个分区：滚过去，可折叠的顺带展开一次 */
    data class Section(val sectionKey: String, val title: UiText) : SettingLocation {
        override val path: List<UiText> get() = listOf(title)
    }

    /** 推入式子页面 */
    data class Page(val route: String, override val path: List<UiText>) : SettingLocation

    /** 首页的某张卡 */
    data class Home(val cardTitle: UiText) : SettingLocation {
        override val path: List<UiText> get() = listOf(uiTextOf(R.string.nav_home), cardTitle)
    }

    /** 任务页启停条上的快捷面板：先切到任务页再把面板打开 */
    data object TasksQuickOptions : SettingLocation {
        override val path: List<UiText> =
            listOf(uiTextOf(R.string.nav_tasks), uiTextOf(R.string.runner_quick_options))
    }

    /** 任务详情：跳转任务页并定位/高亮对应任务 */
    data class TaskDetail(
        val taskName: String,
        override val path: List<UiText> = listOf(uiTextOf(R.string.nav_tasks)),
    ) : SettingLocation

    /** 单任务参数：跳转任务页并打开对应任务参数弹窗 */
    data class TaskOption(
        val taskName: String,
        val optionName: String,
        override val path: List<UiText> = listOf(uiTextOf(R.string.nav_tasks)),
    ) : SettingLocation

    /** 离线排障错误码卡片：打开对应错误码的排障详情抽屉/弹窗 */
    data class ErrorCodeCard(
        val code: String,
        override val path: List<UiText> = listOf(uiTextOf(R.string.settings_section_log_diagnostics)),
    ) : SettingLocation

    /** 工作台速查卡或 L3 离线场景帮助卡 */
    data class WorkbenchGuide(
        val topicId: String,
        val isHelpScene: Boolean = false,
        override val path: List<UiText> = listOf(uiTextOf(R.string.settings_section_user_guide)),
    ) : SettingLocation
}

val SettingLocation.category: SearchResultCategory
    get() = when (this) {
        is SettingLocation.Section,
        is SettingLocation.Page,
        is SettingLocation.Home,
        SettingLocation.TasksQuickOptions,
        -> SearchResultCategory.SETTINGS
        is SettingLocation.TaskDetail -> SearchResultCategory.TASKS
        is SettingLocation.TaskOption -> SearchResultCategory.TASK_OPTIONS
        is SettingLocation.ErrorCodeCard -> SearchResultCategory.ERROR_CODES
        is SettingLocation.WorkbenchGuide -> SearchResultCategory.WORKBENCH_GUIDES
    }

/** 条目只在某些条件下才渲染；不满足就别出现在结果里，否则点了定位不到 */
enum class SearchCondition { PIP_SUPPORTED, TELEMETRY_DECLARED, BACKGROUND_MODE, FOREGROUND_MODE, FOREGROUND_ALLOWED, CONTROLLER_CHOICE, VDM_SUPPORTED }

/**
 * @param keywords 空格分隔的同义词，走字符串资源才能跟着语言走
 * @param anchor 复合控件的子项借外层锚点
 */
data class SettingSearchEntry(
    val title: UiText,
    val location: SettingLocation,
    val anchor: String,
    val description: UiText? = null,
    val keywords: UiText? = null,
    val condition: SearchCondition? = null,
)

/** 单个搜索分类下的命中分组，供 LazyColumn 折叠与 Top-5 截断使用 */
data class SearchResultGroup(
    val category: SearchResultCategory,
    val items: List<SearchableSetting>,
)

/** 只收常显项：依赖其它开关才出现的子项定位不到，交给父项 */
object SettingSearchIndex {

    private fun section(key: String, titleRes: Int) = SettingLocation.Section(key, uiTextOf(titleRes))

    private val userGuide = section(SettingsSections.USER_GUIDE, R.string.settings_section_user_guide)
    private val display = section(SettingsSections.DISPLAY, R.string.settings_section_display_notifications)
    private val taskSettings = section(SettingsSections.DURATION, R.string.settings_group_task)
    private val log = section(SettingsSections.LOG, R.string.settings_section_log_diagnostics)
    private val tools = section(SettingsSections.TOOLS, R.string.settings_section_tools)
    private val backup = section(SettingsSections.BACKUP, R.string.settings_section_resources_config_update)
    private val pi = section(SettingsSections.PI, R.string.settings_section_developer_mode)
    private val mcp = section(SettingsSections.MCP, R.string.settings_section_developer_mode)
    private val ai = section(SettingsSections.AI, R.string.settings_section_performance_inference)
    private val experimental = section(SettingsSections.EXPERIMENTAL, R.string.settings_section_experimental)
    private val other = section(SettingsSections.OTHER, R.string.settings_section_runtime_permissions)
    private val about = section(SettingsSections.ABOUT, R.string.settings_about)

    private val notificationPage = SettingLocation.Page(
        Routes.NOTIFICATION_SETTINGS,
        listOf(uiTextOf(R.string.nav_settings), uiTextOf(R.string.notification_settings_title)),
    )

    private val wallpaperPage = SettingLocation.Page(
        Routes.WALLPAPER,
        listOf(uiTextOf(R.string.nav_settings), uiTextOf(R.string.wallpaper_title)),
    )

    private fun entry(
        titleRes: Int,
        location: SettingLocation,
        anchor: String,
        descRes: Int? = null,
        keywordsRes: Int? = null,
        condition: SearchCondition? = null,
    ) = SettingSearchEntry(
        title = uiTextOf(titleRes),
        location = location,
        anchor = anchor,
        description = descRes?.let { uiTextOf(it) },
        keywords = keywordsRes?.let { uiTextOf(it) },
        condition = condition,
    )

    val staticEntries: List<SettingSearchEntry> = listOf(
        entry(R.string.settings_section_user_guide, userGuide, SettingAnchors.USER_GUIDE, keywordsRes = R.string.search_keywords_user_guide),
        entry(R.string.settings_update_auto_check, backup, SettingAnchors.AUTO_CHECK_UPDATE, keywordsRes = R.string.search_keywords_update),
        entry(R.string.settings_update_auto_download, backup, SettingAnchors.AUTO_DOWNLOAD_UPDATE, R.string.settings_update_auto_download_desc, R.string.search_keywords_auto_download_update),
        entry(R.string.settings_announcements_auto_fetch, backup, SettingAnchors.AUTO_FETCH_ANNOUNCEMENTS, R.string.settings_announcements_auto_fetch_desc),
        entry(R.string.settings_log_debug, log, SettingAnchors.LOG_DEBUG, R.string.settings_log_debug_desc),
        entry(R.string.settings_log_info, log, SettingAnchors.LOG_INFO, R.string.settings_log_info_desc),
        entry(R.string.settings_log_warn, log, SettingAnchors.LOG_WARN, R.string.settings_log_warn_desc),
        entry(R.string.log_archive_title, log, SettingAnchors.RUN_LOG_ARCHIVE, R.string.settings_log_archive_desc),
        entry(R.string.app_log_title, log, SettingAnchors.APP_LOG, R.string.settings_log_error_desc),
        entry(R.string.log_export_title, log, SettingAnchors.EXPORT_LOGS, R.string.settings_log_export_desc),
        entry(R.string.settings_debug_mode, pi, SettingAnchors.DEBUG_MODE, R.string.settings_debug_mode_desc),
        entry(R.string.settings_save_on_error, log, SettingAnchors.SAVE_ON_ERROR),
        entry(R.string.settings_theme, display, SettingAnchors.THEME, keywordsRes = R.string.search_keywords_theme),
        entry(R.string.settings_theme_style, display, SettingAnchors.THEME_STYLE, R.string.ui_style_picker_hint, R.string.ui_style_search_keywords),
        entry(R.string.settings_ui_scale, display, SettingAnchors.UI_SCALE, R.string.settings_ui_scale_desc, R.string.search_keywords_ui_scale),
        entry(R.string.wallpaper_title, display, SettingAnchors.WALLPAPER, R.string.wallpaper_desc, R.string.search_keywords_wallpaper),
        entry(R.string.settings_language, display, SettingAnchors.LANGUAGE, keywordsRes = R.string.search_keywords_language),
        entry(R.string.settings_duration_limit_enabled, taskSettings, SettingAnchors.DURATION_LIMIT, keywordsRes = R.string.search_keywords_duration),
        entry(R.string.queue_resilience_continue_on_failure_title, taskSettings, SettingAnchors.CONTINUE_ON_FAILURE, R.string.queue_resilience_continue_on_failure_desc, R.string.search_keywords_continue_on_failure),
        entry(
            R.string.settings_skip_start_app_in_world_title,
            taskSettings,
            SettingAnchors.SKIP_START_APP_WHEN_IN_WORLD,
            R.string.settings_skip_start_app_in_world_desc,
            R.string.search_keywords_skip_start_app_in_world,
        ),
        entry(
            R.string.settings_auto_relaunch_recovery_title,
            taskSettings,
            SettingAnchors.AUTO_RELAUNCH_RECOVERY,
            R.string.settings_auto_relaunch_recovery_desc,
            R.string.search_keywords_auto_relaunch_recovery,
        ),
        entry(
            R.string.settings_auto_relaunch_unexpected_failure_title,
            taskSettings,
            SettingAnchors.AUTO_RELAUNCH_ON_UNEXPECTED_FAILURE,
            R.string.settings_auto_relaunch_unexpected_failure_desc,
            R.string.search_keywords_auto_relaunch_unexpected_failure,
        ),
        entry(
            R.string.settings_auto_relaunch_reset_on_recovery_title,
            taskSettings,
            SettingAnchors.AUTO_RELAUNCH_RESET_ON_RECOVERY,
            R.string.settings_auto_relaunch_reset_on_recovery_desc,
            R.string.search_keywords_auto_relaunch_reset_on_recovery,
        ),
        entry(R.string.notification_settings_title, display, SettingAnchors.NOTIFICATION_SETTINGS, keywordsRes = R.string.search_keywords_notification),
        entry(R.string.config_export_title, backup, SettingAnchors.EXPORT_CONFIG, R.string.config_export_desc, R.string.search_keywords_backup),
        entry(R.string.config_import_title, backup, SettingAnchors.IMPORT_CONFIG, R.string.config_import_desc, R.string.search_keywords_backup),
        entry(R.string.config_import_share_code_title, backup, SettingAnchors.IMPORT_SHARE_CODE, R.string.config_import_share_code_desc, R.string.search_keywords_backup),
        entry(R.string.settings_reset_all_defaults, backup, SettingAnchors.RESET_ALL_DEFAULTS, R.string.settings_reset_all_defaults_summary, R.string.search_keywords_backup),
        entry(R.string.pi_reinstall_title, pi, SettingAnchors.REINSTALL_PI, R.string.pi_reinstall_desc),
        entry(R.string.mcp_settings_entry_title, mcp, SettingAnchors.MCP_SETTINGS, R.string.mcp_settings_entry_desc),
        entry(R.string.ai_settings_entry_title, ai, SettingAnchors.AI_SETTINGS, R.string.ai_settings_entry_desc),
        entry(
            R.string.settings_device_config_check_title,
            ai,
            SettingAnchors.DEVICE_CONFIG_CHECK,
            R.string.settings_device_config_check_desc,
            R.string.search_keywords_device_config,
        ),
        entry(
            R.string.settings_ai_ep_title,
            ai,
            SettingAnchors.AI_INFERENCE_EP,
            R.string.settings_ai_ep_desc,
            R.string.search_keywords_ai_inference,
        ),
        entry(
            R.string.settings_ai_experimental_mobile_models_title,
            ai,
            SettingAnchors.AI_EXPERIMENTAL_MOBILE_MODELS,
            R.string.settings_ai_experimental_mobile_models_desc,
            R.string.search_keywords_ai_inference,
        ),
        entry(
            R.string.settings_ai_threads_title,
            ai,
            SettingAnchors.AI_INFERENCE_THREADS,
            R.string.settings_ai_inference_desc,
            R.string.search_keywords_ai_inference,
        ),
        entry(
            R.string.settings_ai_precision_section,
            ai,
            SettingAnchors.AI_INFERENCE_PRECISION,
            R.string.settings_ai_inference_desc,
            R.string.search_keywords_ai_inference,
        ),
        entry(
            R.string.onnx_bench_title,
            ai,
            SettingAnchors.ONNX_BENCHMARK,
            R.string.onnx_bench_subtitle,
            R.string.search_keywords_ai_inference,
        ),
        entry(
            R.string.settings_experimental_tasks_title,
            experimental,
            SettingAnchors.EXPERIMENTAL_TASKS,
            R.string.settings_experimental_tasks_desc,
            R.string.search_keywords_experimental_tasks,
        ),
        entry(
            R.string.lab_shutdown_on_task_end_title,
            experimental,
            SettingAnchors.SHUTDOWN_AFTER_TASK,
            R.string.lab_shutdown_on_task_end_desc,
        ),
        entry(
            R.string.settings_fish_det_lut_title,
            experimental,
            SettingAnchors.FISH_DET_LUT,
            R.string.settings_fish_det_lut_enable_desc,
            R.string.search_keywords_fish_det_lut,
        ),
        entry(R.string.fishing_stats_entry_title, tools, SettingAnchors.FISHING_STATS, R.string.fishing_stats_entry_desc, R.string.search_keywords_fishing_stats),
        entry(R.string.account_multi_toggle_title, tools, SettingAnchors.MULTI_ACCOUNT_STATS, R.string.account_multi_toggle_desc),
        entry(R.string.flower_workbench_title, tools, SettingAnchors.FLOWER_WORKBENCH, R.string.flower_workbench_summary),
        entry(
            R.string.recipe_workbench_title,
            tools,
            SettingAnchors.RECIPE_WORKBENCH,
            R.string.recipe_workbench_subtitle,
            R.string.recipe_workbench_search_keywords,
        ),
        entry(R.string.redeem_sync_entry_title, tools, SettingAnchors.REDEEM_CODES, R.string.redeem_sync_entry_desc),
        entry(R.string.permission_backend, other, SettingAnchors.BACKEND, keywordsRes = R.string.search_keywords_backend),
        entry(
            R.string.settings_preserve_root_privilege,
            other,
            SettingAnchors.PRESERVE_ROOT_PRIVILEGE,
            R.string.settings_preserve_root_privilege_desc,
            R.string.search_keywords_preserve_root,
        ),
        entry(
            R.string.settings_vd_focus_boost,
            other,
            SettingAnchors.VIRTUAL_DISPLAY_FOCUS_BOOST,
            R.string.settings_vd_focus_boost_desc,
            R.string.search_keywords_vd_focus_boost,
        ),
        entry(R.string.settings_resolution, other, SettingAnchors.RESOLUTION, keywordsRes = R.string.search_keywords_resolution),
        entry(
            R.string.settings_virtual_display_backend_title,
            other,
            SettingAnchors.VIRTUAL_DISPLAY_BACKEND,
            R.string.settings_virtual_display_backend_desc,
            R.string.search_keywords_virtual_display_backend,
            condition = SearchCondition.VDM_SUPPORTED,
        ),
        entry(R.string.settings_volume_estop, other, SettingAnchors.VOLUME_ESTOP, R.string.settings_volume_estop_summary),
        entry(
            R.string.settings_preview_smoothness_title,
            experimental,
            SettingAnchors.PREVIEW_SMOOTHNESS,
            R.string.settings_preview_smoothness_risk_desc,
            R.string.search_keywords_preview_smoothness,
        ),
        entry(R.string.settings_pip_on_home, display, SettingAnchors.PIP_ON_HOME, R.string.settings_pip_on_home_desc, condition = SearchCondition.PIP_SUPPORTED),
        entry(R.string.settings_telemetry, log, SettingAnchors.TELEMETRY, R.string.settings_telemetry_desc, keywordsRes = R.string.search_keywords_telemetry),
        entry(R.string.settings_about, about, SettingAnchors.ABOUT, keywordsRes = R.string.search_keywords_about),

        entry(R.string.wallpaper_enable, wallpaperPage, SettingAnchors.WALLPAPER_ENABLE, R.string.wallpaper_desc, R.string.search_keywords_wallpaper),

        entry(R.string.notification_section_live, notificationPage, SettingAnchors.NOTIFY_LIVE_STYLE, keywordsRes = R.string.search_keywords_live),
        // 样式页入口看本机能力才出现，借常显的展示方式锚点落到同一节
        entry(R.string.live_style_title, notificationPage, SettingAnchors.NOTIFY_LIVE_STYLE, R.string.live_style_entry_desc, R.string.search_keywords_live_style),
        entry(R.string.notification_enable, notificationPage, SettingAnchors.NOTIFY_ENABLE),
        entry(R.string.notification_popup, notificationPage, SettingAnchors.NOTIFY_ENABLE),
        entry(R.string.notification_send_on_complete, notificationPage, SettingAnchors.NOTIFY_ON_COMPLETE),
        entry(R.string.notification_send_on_error, notificationPage, SettingAnchors.NOTIFY_ON_ERROR),
        entry(R.string.notification_send_on_service_died, notificationPage, SettingAnchors.NOTIFY_ON_SERVICE_DIED),
        entry(R.string.notification_send_on_manual_stop, notificationPage, SettingAnchors.NOTIFY_ON_MANUAL_STOP, R.string.notification_send_on_manual_stop_desc),
        entry(R.string.notification_progress_enabled, notificationPage, SettingAnchors.NOTIFY_PROGRESS, R.string.notification_progress_enabled_desc),
        entry(R.string.notification_include_fishing_summary, notificationPage, SettingAnchors.NOTIFY_FISHING_SUMMARY, R.string.notification_include_fishing_summary_desc),
        entry(R.string.notification_compact_report, notificationPage, SettingAnchors.NOTIFY_COMPACT_REPORT, R.string.notification_compact_report_desc),
        entry(R.string.notification_include_log_details, notificationPage, SettingAnchors.NOTIFY_LOG_DETAILS),
        entry(R.string.notification_attach_screenshot, notificationPage, SettingAnchors.NOTIFY_SCREENSHOT),

        entry(R.string.settings_run_mode, SettingLocation.Home(uiTextOf(R.string.settings_run_mode)), SettingAnchors.RUN_MODE, keywordsRes = R.string.search_keywords_run_mode, condition = SearchCondition.FOREGROUND_ALLOWED),
        entry(R.string.settings_overlay_mode, SettingLocation.Home(uiTextOf(R.string.settings_overlay_mode)), SettingAnchors.OVERLAY_MODE, keywordsRes = R.string.search_keywords_overlay, condition = SearchCondition.FOREGROUND_MODE),
        entry(R.string.permission_section, SettingLocation.Home(uiTextOf(R.string.permission_section)), SettingAnchors.PERMISSIONS, keywordsRes = R.string.search_keywords_permissions),
        entry(R.string.foreground_resolution_title, SettingLocation.Home(uiTextOf(R.string.foreground_resolution_title)), SettingAnchors.FOREGROUND_RESOLUTION, keywordsRes = R.string.search_keywords_resolution, condition = SearchCondition.FOREGROUND_MODE),
        entry(R.string.settings_controller, SettingLocation.Home(uiTextOf(R.string.settings_controller)), SettingAnchors.CONTROLLER, condition = SearchCondition.CONTROLLER_CHOICE),
        entry(R.string.settings_resource, SettingLocation.Home(uiTextOf(R.string.settings_resource)), SettingAnchors.RESOURCE),

        entry(R.string.settings_screen_saver_auto, SettingLocation.TasksQuickOptions, SettingAnchors.SCREEN_SAVER, keywordsRes = R.string.search_keywords_screen_saver, condition = SearchCondition.BACKGROUND_MODE),
        entry(R.string.quick_setting_close_app_after_task, SettingLocation.TasksQuickOptions, SettingAnchors.CLOSE_APP_AFTER_TASK, condition = SearchCondition.BACKGROUND_MODE),
        entry(
            R.string.settings_disable_live_preview_title,
            SettingLocation.TasksQuickOptions,
            SettingAnchors.DISABLE_LIVE_PREVIEW,
            R.string.settings_disable_live_preview_desc,
            R.string.search_keywords_disable_live_preview,
            condition = SearchCondition.BACKGROUND_MODE,
        ),
        entry(R.string.quick_setting_touch_preview, SettingLocation.TasksQuickOptions, SettingAnchors.TOUCH_PREVIEW),
    )

    /**
     * PI 带来的选项：`setting[]` 分区、没进分区的全局选项、资源与控制器选项
     *
     * 只收顶层（depth 0）：子选项要父选项选到某个分支才出现，定位不到
     */
    fun projectEntries(
        sections: List<OptionSectionState>,
        globalOptions: List<OptionEditorState>,
        resourceOptions: List<OptionEditorState>,
        controllerOptions: List<OptionEditorState>,
    ): List<SettingSearchEntry> = buildList {
        val grouped = mutableSetOf<String>()
        sections.forEach { section ->
            val location = SettingLocation.Section(
                SettingsSections.projectSection(section.name),
                uiTextFromProject(section.label),
            )
            section.options.forEach { grouped += it.name }
            // 同一个选项能进好几个分区，锚点跟着分区走，每处各一个靶子
            addOptions(section.options, location, location.sectionKey)
        }
        addOptions(
            globalOptions.filterNot { it.name in grouped },
            SettingLocation.Section(SettingsSections.PI_GLOBAL, uiTextOf(R.string.settings_group_task)),
            SettingsSections.PI_GLOBAL,
        )
        addOptions(
            resourceOptions,
            SettingLocation.Section(SettingsSections.PI_RESOURCE, uiTextOf(R.string.settings_section_resource_option)),
            SettingsSections.PI_RESOURCE,
        )
        addOptions(
            controllerOptions,
            SettingLocation.Section(SettingsSections.PI_CONTROLLER, uiTextOf(R.string.settings_section_controller_option)),
            SettingsSections.PI_CONTROLLER,
        )
    }

    /**
     * 汇总全量动态条目：63 任务 + 全部任务选项与全局条件子项（覆盖 436 项）+ 125 错误码 + 工作台/离线场景指南。
     *
     * 绝不写入 [SettingAnchors] 或 [staticEntries]，保证 `SettingSearchTest` 反射契约零破坏。
     */
    fun dynamicEntries(
        project: ProjectDefinition?,
        helpIndex: HelpIndexDocument?,
        isEnglish: Boolean,
    ): List<SettingSearchEntry> = buildList {
        if (project != null) {
            addAll(globalConditionalOptionEntries(project))
            addAll(taskEntries(project, helpIndex))
            addAll(taskOptionEntries(project))
        }
        if (helpIndex != null) {
            addAll(errorCodeEntries(helpIndex, isEnglish))
            addAll(workbenchAndSceneEntries(helpIndex, isEnglish))
        }
    }

    /** 63 项 PI 自动化任务搜索条目（含任务 ID、组别与说明，支持双语与拼音检索）。 */
    fun taskEntries(
        project: ProjectDefinition,
        helpIndex: HelpIndexDocument? = null,
    ): List<SettingSearchEntry> {
        val groupsByName = project.groups.associateBy { it.name }
        return project.tasks.map { task ->
            val groupName = task.groups.firstOrNull()
            val groupLabel = groupName?.let { groupsByName[it]?.label }?.takeIf(String::isNotBlank)
            val helpSummary = helpIndex?.findTask(task.name)
            val path = buildList {
                add(uiTextOf(R.string.nav_tasks))
                if (groupLabel != null) add(uiTextFromProject(groupLabel))
            }
            val keywords = buildList {
                add(task.name)
                if (task.entry != task.name) add(task.entry)
                if (groupName != null) add(groupName)
                if (groupLabel != null) add(groupLabel)
                add(task.maturity.name)
                helpSummary?.label?.takeIf { it.isNotBlank() && it != task.label }?.let(::add)
            }.joinToString(" ")

            SettingSearchEntry(
                title = uiTextFromProject(task.label.ifBlank { task.name }),
                location = SettingLocation.TaskDetail(taskName = task.name, path = path),
                anchor = SettingAnchors.taskDetail(task.name),
                description = task.description?.takeIf(String::isNotBlank)?.let(::uiTextFromProject),
                keywords = uiTextFromProject(keywords),
            )
        }
    }

    /**
     * 全部任务直属及条件子选项（DFS 展开，防环），点击后经 [SettingLocation.TaskOption] 定位至对应任务参数弹窗。
     */
    fun taskOptionEntries(project: ProjectDefinition): List<SettingSearchEntry> = buildList {
        for (task in project.tasks) {
            val taskLabel = task.label.ifBlank { task.name }
            val path = listOf(uiTextOf(R.string.nav_tasks), uiTextFromProject(taskLabel))
            val visited = linkedSetOf<String>()

            fun visitOption(optName: String) {
                if (!visited.add(optName)) return
                val opt = project.options[optName] ?: return
                add(
                    SettingSearchEntry(
                        title = uiTextFromProject(opt.label.ifBlank { opt.name }),
                        location = SettingLocation.TaskOption(
                            taskName = task.name,
                            optionName = opt.name,
                            path = path,
                        ),
                        anchor = SettingAnchors.taskOption(task.name, opt.name),
                        description = opt.description?.takeIf(String::isNotBlank)?.let(::uiTextFromProject),
                        keywords = uiTextFromProject(buildOptionKeywords(opt, ownerHint = "${task.name} $taskLabel")),
                    ),
                )
                for (case in opt.casesOrEmpty()) {
                    for (child in case.childOptionNames) {
                        visitOption(child)
                    }
                }
            }

            for (rootOpt in task.optionNames) {
                visitOption(rootOpt)
            }
        }
    }

    /**
     * 全局选项的条件子项（如 `Game_CustomPackage`、`Global_FootprintsUnifiedScheduleTime`）：
     * 借父全局选项锚点落回设置页，使 `project.options` 全量 436 项覆盖率达到 100%。
     */
    fun globalConditionalOptionEntries(project: ProjectDefinition): List<SettingSearchEntry> = buildList {
        val sectionByGlobal = buildMap<String, Pair<String, UiText>> {
            for (section in project.settingSections) {
                val sectionKey = SettingsSections.projectSection(section.name)
                val title = uiTextFromProject(section.label.ifBlank { section.name })
                for (optName in section.optionNames) {
                    putIfAbsent(optName, sectionKey to title)
                }
            }
        }
        val visited = linkedSetOf<String>()
        for (rootName in project.globalOptionNames) {
            val rootOpt = project.options[rootName] ?: continue
            val (sectionKey, sectionTitle) = sectionByGlobal[rootName]
                ?: (SettingsSections.PI_GLOBAL to uiTextOf(R.string.settings_group_task))
            val location = SettingLocation.Section(sectionKey, sectionTitle)
            val parentAnchor = SettingAnchors.projectOption(sectionKey, rootName)

            fun visitChild(optName: String) {
                if (!visited.add(optName)) return
                val opt = project.options[optName] ?: return
                add(
                    SettingSearchEntry(
                        title = uiTextFromProject(opt.label.ifBlank { opt.name }),
                        location = location,
                        anchor = parentAnchor,
                        description = opt.description?.takeIf(String::isNotBlank)?.let(::uiTextFromProject),
                        keywords = uiTextFromProject(buildOptionKeywords(opt, ownerHint = "$rootName ${rootOpt.label}")),
                    ),
                )
                for (case in opt.casesOrEmpty()) {
                    for (child in case.childOptionNames) {
                        visitChild(child)
                    }
                }
            }

            visited += rootName
            for (case in rootOpt.casesOrEmpty()) {
                for (child in case.childOptionNames) {
                    visitChild(child)
                }
            }
        }
    }

    /** 125 条离线错误码与预检失败码搜索条目（同时收录中英文标题、原因与错误码本身）。 */
    fun errorCodeEntries(
        helpIndex: HelpIndexDocument,
        isEnglish: Boolean,
    ): List<SettingSearchEntry> = helpIndex.errors.map { err ->
        val primary = err.localized(isEnglish)
        val secondary = err.localized(!isEnglish)
        val displayTitle = primary.title.ifBlank { secondary.title }.ifBlank { err.code }
        val desc = primary.cause.ifBlank { primary.hint }.ifBlank { secondary.cause }
        val keywords = buildList {
            add(err.code)
            if (err.domain.isNotBlank()) add(err.domain)
            if (err.source.isNotBlank()) add(err.source)
            if (err.userHintKey.isNotBlank()) add(err.userHintKey)
            if (primary.hint.isNotBlank()) add(primary.hint)
            if (primary.nextActionLabel.isNotBlank()) add(primary.nextActionLabel)
            if (secondary.title.isNotBlank() && secondary.title != displayTitle) add(secondary.title)
            if (secondary.hint.isNotBlank()) add(secondary.hint)
            if (secondary.cause.isNotBlank()) add(secondary.cause)
        }.joinToString(" ")

        SettingSearchEntry(
            title = uiTextFromProject("${err.code} · $displayTitle"),
            location = SettingLocation.ErrorCodeCard(
                code = err.code,
                path = listOf(
                    uiTextOf(R.string.settings_section_log_diagnostics),
                    uiTextFromProject(err.code),
                ),
            ),
            anchor = SettingAnchors.errorCode(err.code),
            description = desc.takeIf(String::isNotBlank)?.let(::uiTextFromProject),
            keywords = uiTextFromProject(keywords),
        )
    }

    /** 工作台速查卡与 L3 离线场景帮助卡搜索条目（双语关键词同步入索引）。 */
    fun workbenchAndSceneEntries(
        helpIndex: HelpIndexDocument,
        isEnglish: Boolean,
    ): List<SettingSearchEntry> = buildList {
        for (wb in helpIndex.workbenches) {
            val primary = wb.localized(isEnglish)
            val secondary = wb.localized(!isEnglish)
            val title = primary.title.ifBlank { secondary.title }.ifBlank { wb.id }
            val summary = primary.summary.ifBlank { secondary.summary }
            val keywords = buildList {
                add(wb.id)
                if (wb.docSlug.isNotBlank()) add(wb.docSlug)
                if (secondary.title.isNotBlank() && secondary.title != title) add(secondary.title)
                if (secondary.summary.isNotBlank()) add(secondary.summary)
                addAll(primary.steps)
                addAll(primary.pitfalls)
                addAll(secondary.steps)
            }.joinToString(" ")

            add(
                SettingSearchEntry(
                    title = uiTextFromProject(title),
                    location = SettingLocation.WorkbenchGuide(
                        topicId = wb.id,
                        isHelpScene = false,
                        path = listOf(
                            uiTextOf(R.string.settings_section_user_guide),
                            uiTextFromProject(wb.id),
                        ),
                    ),
                    anchor = SettingAnchors.workbenchGuide(wb.id, isHelpScene = false),
                    description = summary.takeIf(String::isNotBlank)?.let(::uiTextFromProject),
                    keywords = uiTextFromProject(keywords),
                ),
            )
        }
        for (scene in helpIndex.helpScenes) {
            val primary = scene.localized(isEnglish)
            val secondary = scene.localized(!isEnglish)
            val title = primary.title.ifBlank { secondary.title }.ifBlank { scene.id }
            val summary = primary.summary.ifBlank { secondary.summary }
            val keywords = buildList {
                add(scene.id)
                if (scene.docSlug.isNotBlank()) add(scene.docSlug)
                if (secondary.title.isNotBlank() && secondary.title != title) add(secondary.title)
                if (secondary.summary.isNotBlank()) add(secondary.summary)
                addAll(primary.steps)
                addAll(primary.tips)
                addAll(secondary.steps)
            }.joinToString(" ")

            add(
                SettingSearchEntry(
                    title = uiTextFromProject(title),
                    location = SettingLocation.WorkbenchGuide(
                        topicId = scene.id,
                        isHelpScene = true,
                        path = listOf(
                            uiTextOf(R.string.settings_section_user_guide),
                            uiTextFromProject(scene.id),
                        ),
                    ),
                    anchor = SettingAnchors.workbenchGuide(scene.id, isHelpScene = true),
                    description = summary.takeIf(String::isNotBlank)?.let(::uiTextFromProject),
                    keywords = uiTextFromProject(keywords),
                ),
            )
        }
    }

    private fun buildOptionKeywords(opt: OptionDefinition, ownerHint: String): String = buildList {
        add(opt.name)
        if (ownerHint.isNotBlank()) add(ownerHint)
        for (case in opt.casesOrEmpty()) {
            add(case.name)
            if (case.label.isNotBlank() && case.label != case.name) add(case.label)
            case.description?.takeIf(String::isNotBlank)?.let(::add)
        }
        if (opt is OptionDefinition.Input) {
            for (field in opt.fields) {
                add(field.name)
                if (field.label.isNotBlank() && field.label != field.name) add(field.label)
            }
        }
    }.joinToString(" ")

    private fun MutableList<SettingSearchEntry>.addOptions(
        options: List<OptionEditorState>,
        location: SettingLocation.Section,
        scope: String,
    ) {
        options.filter { it.depth == 0 }.forEach { option ->
            add(
                SettingSearchEntry(
                    title = uiTextFromProject(option.label.ifBlank { option.name }),
                    location = location,
                    anchor = SettingAnchors.projectOption(scope, option.name),
                    description = option.description?.let { uiTextFromProject(it) },
                    keywords = uiTextFromProject(option.name),
                ),
            )
        }
    }
}

private fun SettingLocation.exactIdentifier(): String? = when (this) {
    is SettingLocation.TaskDetail -> taskName
    is SettingLocation.TaskOption -> optionName
    is SettingLocation.ErrorCodeCard -> code
    is SettingLocation.WorkbenchGuide -> topicId
    else -> null
}

private fun normalizeSearchText(raw: String): String {
    if (raw.isEmpty()) return ""
    val nfkc = if (Normalizer.isNormalized(raw, Normalizer.Form.NFKC)) raw
    else Normalizer.normalize(raw, Normalizer.Form.NFKC)
    return nfkc.lowercase(Locale.ROOT)
}

/** 解析好文本与归一化检索字段的一条；按语言缓存，换语言时重建 */
data class SearchableSetting(
    val entry: SettingSearchEntry,
    val title: String,
    val description: String,
    val keywords: String,
    val path: String,
) {
    internal val exactIdLower: String? = entry.location.exactIdentifier()?.let(::normalizeSearchText)
    internal val titleLower: String = normalizeSearchText(title)
    internal val haystack: String = normalizeSearchText(listOf(title, description, keywords, path).joinToString("\n"))
    internal val titleInitials: String = PinyinSearch.initials(title)
    internal val titlePinyin: String = PinyinSearch.fullPinyin(title)
    internal val haystackInitials: String = PinyinSearch.initials(listOf(title, keywords).joinToString(" "))
}

/**
 * 按语言标签与条目快照缓存预编译的 [SearchableSetting] 列表，
 * 避免反复进出搜索栏时对 ~680 条数据重复做 NFKC 归一与拼音首字母索引。
 */
internal object SettingSearchIndexCache {
    private data class CacheKey(
        val localeKey: String,
        val entries: List<SettingSearchEntry>,
    )

    private val lock = Any()
    private var cachedKey: CacheKey? = null
    private var cachedItems: List<SearchableSetting> = emptyList()

    fun getOrBuild(
        localeKey: String,
        entries: List<SettingSearchEntry>,
        builder: () -> List<SearchableSetting>,
    ): List<SearchableSetting> {
        synchronized(lock) {
            val current = cachedKey
            if (current != null && current.localeKey == localeKey &&
                (current.entries === entries || current.entries == entries)
            ) {
                return cachedItems
            }
        }
        val built = builder()
        synchronized(lock) {
            cachedKey = CacheKey(localeKey, entries)
            cachedItems = built
        }
        return built
    }

    internal fun clearForTest() {
        synchronized(lock) {
            cachedKey = null
            cachedItems = emptyList()
        }
    }
}

object SettingSearchMatcher {

    /**
     * 空格分词 AND 匹配，支持任务 ID、错误码、中文、英文及拼音首字母/全拼：
     * 排序优先级（同级保持清单原序）：
     * 0. 精确 ID / 错误码命中（`exactIdLower == normalizedQuery`）
     * 1. 标题直接字面命中（兼容既有单测排序契约）
     * 2. 标题拼音首字母 / 全拼命中
     * 3. 描述 / 关键词 / 路径字面命中
     * 4. 关键词拼音首字母命中
     */
    fun filter(items: List<SearchableSetting>, query: String): List<SearchableSetting> {
        val normalized = normalizeSearchText(query).trim()
        if (normalized.isEmpty()) return emptyList()
        val tokens = normalized.split(WHITESPACE).filter { it.isNotEmpty() }
        if (tokens.isEmpty()) return emptyList()

        return items
            .mapNotNull { item ->
                val rank = rankItem(item, normalized, tokens) ?: return@mapNotNull null
                item to rank
            }
            .sortedBy { it.second }
            .map { it.first }
    }

    /** 将筛选后的结果按五大业务分类有序聚合，自动剔除空分组。 */
    fun groupByCategory(results: List<SearchableSetting>): List<SearchResultGroup> {
        if (results.isEmpty()) return emptyList()
        val buckets = linkedMapOf<SearchResultCategory, MutableList<SearchableSetting>>()
        for (cat in SearchResultCategory.entries) {
            buckets[cat] = mutableListOf()
        }
        for (item in results) {
            buckets.getValue(item.entry.location.category).add(item)
        }
        return SearchResultCategory.entries.mapNotNull { cat ->
            val list = buckets.getValue(cat)
            if (list.isEmpty()) null else SearchResultGroup(cat, list)
        }
    }

    private fun rankItem(
        item: SearchableSetting,
        normalizedQuery: String,
        tokens: List<String>,
    ): Int? {
        var allTitleLiteral = true
        var allTitleWithPinyin = true
        var allHaystackLiteral = true

        for (token in tokens) {
            val inTitleLiteral = token in item.titleLower
            val inHaystackLiteral = inTitleLiteral || token in item.haystack
            if (!inTitleLiteral) allTitleLiteral = false
            if (!inHaystackLiteral) allHaystackLiteral = false

            if (inTitleLiteral) continue

            val isPinyinCandidate = isAsciiLetters(token)
            val inTitlePinyin = isPinyinCandidate && (
                token in item.titleInitials ||
                    token in item.titlePinyin ||
                    PinyinSearch.matches(item.title, token)
                )
            if (!inTitlePinyin) allTitleWithPinyin = false

            if (inHaystackLiteral || inTitlePinyin) continue

            val inHaystackPinyin = isPinyinCandidate && token in item.haystackInitials
            if (!inHaystackPinyin) return null
        }

        return when {
            item.exactIdLower != null && item.exactIdLower == normalizedQuery -> 0
            allTitleLiteral -> 1
            allTitleWithPinyin -> 2
            allHaystackLiteral -> 3
            else -> 4
        }
    }

    private fun isAsciiLetters(token: String): Boolean {
        if (token.isEmpty()) return false
        for (ch in token) {
            if (ch !in 'a'..'z') return false
        }
        return true
    }

    private val WHITESPACE = Regex("\\s+")
}

data class SettingSearchRequest(
    val entry: SettingSearchEntry,
    val requestedAtMs: Long,
) {
    /** 锚点迟迟没出现就作废，免得过一会儿突然闪一下 */
    fun isFresh(nowMs: Long = SystemClock.uptimeMillis()): Boolean = nowMs - requestedAtMs <= TTL_MS

    companion object {
        const val TTL_MS = 5_000L
    }
}

/**
 * 跨页定位：结果点下去发一个请求，目标页展开、滚动，锚点高亮后消费掉
 *
 * 进程级单例：请求要跨过 tab 切换与子页面推入，挂在哪个页面的 VM 上都活不到那一头
 */
class SettingSearchNavigator(private val clock: () -> Long = SystemClock::uptimeMillis) {

    private val _pending = MutableStateFlow<SettingSearchRequest?>(null)
    val pending: StateFlow<SettingSearchRequest?> = _pending.asStateFlow()

    fun request(entry: SettingSearchEntry) {
        _pending.value = SettingSearchRequest(entry, clock())
    }

    /** 只消费自己那一个：新请求已经顶上来时不能把它清掉 */
    fun consume(request: SettingSearchRequest) {
        _pending.compareAndSet(request, null)
    }
}
