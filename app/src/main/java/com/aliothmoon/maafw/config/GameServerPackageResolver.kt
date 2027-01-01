package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.OptionEditorState
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ResolvedConfiguredTask
import com.aliothmoon.maafw.domain.ResolvedRunConfiguration
import com.aliothmoon.maafw.domain.UserConfiguration

/** 任务级 `StartApp_Server` 与全局 `Game_ClientServer` 覆写不一致时的结构化告警信息。 */
data class StartAppServerMismatch(
    val taskServerCase: String,
    val taskServerLabel: String,
    val taskPackage: String?,
    val globalServerCase: String,
    val globalServerLabel: String,
    val globalPackage: String?,
)

/**
 * 多服游戏客户端包名解析单一事实源（官服 / B服 / 国际服 / 自定义包名）。
 * 同时服务于 `display.json` 目标包名导出与虚拟屏/MCP 默认目标包名解析。
 */
object GameServerPackageResolver {

    const val OFFICIAL_GAME_PACKAGE = "com.miHoYo.Planet"
    const val BILIBILI_GAME_PACKAGE = "com.miHoYo.Planet.bilibili"
    const val GLOBAL_GAME_PACKAGE = "com.HoYoverse.Planet"

    const val OPTION_GLOBAL_SERVER = "Game_ClientServer"
    const val OPTION_GLOBAL_CUSTOM_PACKAGE = "Game_CustomPackage"
    const val OPTION_START_APP_SERVER = "StartApp_Server"
    const val OPTION_START_APP_PACKAGE = "StartApp_Package"
    const val OPTION_STOP_APP_SERVER = "StopApp_Server"
    const val OPTION_STOP_APP_PACKAGE = "StopApp_Package"

    const val CASE_FOLLOW_GLOBAL = "follow_global"
    const val CASE_OFFICIAL = "official"
    const val CASE_BILIBILI = "bilibili"
    const val CASE_GLOBAL = "global"
    const val CASE_CUSTOM = "custom"

    /**
     * 经实机核验的服务器渠道启动 Activity 映射（包名 -> 完整或相对 Activity 类名）。
     * 当前全仓尚未对官服 / B服 / 国际服的固定入口 Activity 完成真机验证，默认留空以平滑回落纯包名
     * （由 PackageManager.getLaunchIntentForPackage 解析），后续验证完成后可直接在此登记而无需改动调用方。
     */
    internal val VERIFIED_LAUNCH_ACTIVITIES: Map<String, String> = emptyMap()

    /**
     * 解析拉起目标规格：
     * - 输入已包含合法 `pkg/Activity` 时原样保留；
     * - 仅传纯包名时优先查询 [VERIFIED_LAUNCH_ACTIVITIES] 拼装 `pkg/Activity`，未命中则平滑回落纯包名。
     */
    @JvmStatic
    fun resolveLaunchTarget(packageName: String): String =
        resolveLaunchTarget(packageName, VERIFIED_LAUNCH_ACTIVITIES)

    internal fun resolveLaunchTarget(
        packageName: String,
        launchActivityMap: Map<String, String>,
    ): String {
        val trimmed = packageName.trim()
        if (trimmed.isEmpty()) return ""
        val slashIndex = trimmed.indexOf('/')
        if (slashIndex >= 0) {
            val pkg = trimmed.substring(0, slashIndex).trim()
            val activity = trimmed.substring(slashIndex + 1).trim()
            if (pkg.isEmpty()) return ""
            if (activity.isNotEmpty() && '/' !in activity && activity.none(Char::isWhitespace)) {
                return "$pkg/$activity"
            }
            // 尾随孤立斜杠或异常后缀时剥离回纯包名，避免构造非法 ComponentName
            return lookupMappedLaunchTarget(pkg, launchActivityMap)
        }
        return lookupMappedLaunchTarget(trimmed, launchActivityMap)
    }

    private fun lookupMappedLaunchTarget(
        cleanPackage: String,
        launchActivityMap: Map<String, String>,
    ): String {
        val mappedActivity = launchActivityMap[cleanPackage]?.trim().orEmpty()
        if (mappedActivity.isEmpty() || '/' in mappedActivity || mappedActivity.any(Char::isWhitespace)) {
            return cleanPackage
        }
        return "$cleanPackage/$mappedActivity"
    }

    /** 去除首尾空白并剥离可选 `/Activity` 后缀；空白输入返回 null。 */
    fun normalizePackageName(raw: String?): String? {
        val trimmed = raw?.trim().orEmpty()
        if (trimmed.isEmpty()) return null
        return trimmed.substringBefore('/').trim().takeIf { it.isNotEmpty() }
    }

    /** 将服务器下拉选项值与自定义输入映射为干净包名；`follow_global` 或未知值返回 null。 */
    fun resolveServerCase(serverCase: String?, customPackage: String?): String? = when (serverCase?.trim()) {
        CASE_OFFICIAL -> OFFICIAL_GAME_PACKAGE
        CASE_BILIBILI -> BILIBILI_GAME_PACKAGE
        CASE_GLOBAL -> GLOBAL_GAME_PACKAGE
        CASE_CUSTOM -> normalizePackageName(customPackage)
        else -> null
    }

    /**
     * 按 PI V2 优先级解析当前用户配置的目标游戏包名：
     * 1. 活跃配置中 `PetitStartApp` 的任务级 `StartApp_Server`（非 `follow_global` 时覆写全局，含 `custom` 级联 `StartApp_Package`）；
     * 2. 全局选项 `Game_ClientServer`（及其级联 `Game_CustomPackage`）；
     * 3. 最终回落 [defaultPackage]（官服）。
     */
    fun resolveConfiguredPackage(
        userConfig: UserConfiguration?,
        defaultPackage: String = OFFICIAL_GAME_PACKAGE,
    ): String {
        if (userConfig == null) return defaultPackage

        val activeConfig = userConfig.configuration(userConfig.activeConfigurationId)
        val startAppTask = activeConfig?.tasks?.firstOrNull { it.enabled && it.taskName == "PetitStartApp" }
            ?: activeConfig?.tasks?.firstOrNull { it.taskName == "PetitStartApp" }

        val taskServerCase = (startAppTask?.optionValues?.get(OPTION_START_APP_SERVER) as? OptionValue.SingleCase)?.case
        val taskCustomPkg = (startAppTask?.optionValues?.get(OPTION_START_APP_PACKAGE) as? OptionValue.Inputs)
            ?.values?.get("package")
        resolveServerCase(taskServerCase, taskCustomPkg)?.let { return it }

        val globalServerCase = (userConfig.globalOptionValues[OPTION_GLOBAL_SERVER] as? OptionValue.SingleCase)?.case
        val globalCustomPkg = (userConfig.globalOptionValues[OPTION_GLOBAL_CUSTOM_PACKAGE] as? OptionValue.Inputs)
            ?.values?.get("package")
        resolveServerCase(globalServerCase, globalCustomPkg)?.let { return it }

        return defaultPackage
    }

    /** 优先返回看门狗实时锁定的活跃包名，其次解析用户配置，最终回落默认包名。 */
    fun resolveActiveTargetPackage(
        watchdogPackage: String?,
        userConfig: UserConfiguration? = null,
        defaultPackage: String = OFFICIAL_GAME_PACKAGE,
    ): String = normalizePackageName(watchdogPackage)
        ?: resolveConfiguredPackage(userConfig, defaultPackage)

    /** 从当前已解析的会话配置与全局选项同步解析目标游戏包名（供 UI 首帧直接映射区服，避免异步延迟）。 */
    fun resolveConfiguredPackage(
        activeConfiguration: ResolvedRunConfiguration?,
        globalOptions: List<OptionEditorState>,
        defaultPackage: String = OFFICIAL_GAME_PACKAGE,
    ): String {
        val startAppTask = activeConfiguration?.tasks?.firstOrNull { it.enabled && it.taskName == "PetitStartApp" }
            ?: activeConfiguration?.tasks?.firstOrNull { it.taskName == "PetitStartApp" }
        val taskActive = startAppTask?.options
            ?.firstOrNull { it.name == OPTION_START_APP_SERVER }
            ?.activeCases
            ?.firstOrNull()
        val taskCustomPkg = taskActive?.let { extractCustomPackageInput(it.children, OPTION_START_APP_PACKAGE) }
        resolveServerCase(taskActive?.name, taskCustomPkg)?.let { return it }

        val globalActive = globalOptions
            .firstOrNull { it.name == OPTION_GLOBAL_SERVER }
            ?.activeCases
            ?.firstOrNull()
        val globalCustomPkg = globalActive?.let { extractCustomPackageInput(it.children, OPTION_GLOBAL_CUSTOM_PACKAGE) }
        resolveServerCase(globalActive?.name, globalCustomPkg)?.let { return it }

        return defaultPackage
    }

    /**
     * 检测 `PetitStartApp` 的任务级 `StartApp_Server` 是否显式覆写了与全局 `Game_ClientServer` 不同的服务器/包名。
     * - `StartApp_Server == follow_global` 或未声明该选项时返回 null；
     * - 仅当任务级解析结果与全局区服/包名实际分叉时返回 [StartAppServerMismatch]，避免同服选择误报。
     */
    fun detectStartAppServerMismatch(
        task: ResolvedConfiguredTask,
        globalOptions: List<OptionEditorState>,
    ): StartAppServerMismatch? = detectStartAppServerMismatch(task.options, globalOptions)

    fun detectStartAppServerMismatch(
        taskOptions: List<OptionEditorState>,
        globalOptions: List<OptionEditorState>,
    ): StartAppServerMismatch? {
        val taskOpt = taskOptions.firstOrNull { it.name == OPTION_START_APP_SERVER } ?: return null
        val taskActive = taskOpt.activeCases.firstOrNull() ?: return null
        val taskCase = taskActive.name.trim()
        if (taskCase.isEmpty() || taskCase == CASE_FOLLOW_GLOBAL) return null

        val taskCustomPkg = extractCustomPackageInput(taskActive.children, OPTION_START_APP_PACKAGE)
        val taskPkg = resolveServerCase(taskCase, taskCustomPkg)

        val globalOpt = globalOptions.firstOrNull { it.name == OPTION_GLOBAL_SERVER }
        val globalActive = globalOpt?.activeCases?.firstOrNull()
        val globalCase = globalActive?.name?.trim()?.takeIf { it.isNotEmpty() } ?: CASE_OFFICIAL
        val globalLabel = globalActive?.label?.takeIf { it.isNotBlank() } ?: globalCase
        val globalCustomPkg = globalActive?.let {
            extractCustomPackageInput(it.children, OPTION_GLOBAL_CUSTOM_PACKAGE)
        }
        val globalPkg = resolveServerCase(globalCase, globalCustomPkg) ?: OFFICIAL_GAME_PACKAGE

        val sameResolvedPackage = taskPkg != null && taskPkg == globalPkg
        val sameCase = taskCase == globalCase && (taskCase != CASE_CUSTOM || sameResolvedPackage)
        if (sameCase || sameResolvedPackage) return null

        return StartAppServerMismatch(
            taskServerCase = taskCase,
            taskServerLabel = taskActive.label.ifBlank { taskCase },
            taskPackage = taskPkg,
            globalServerCase = globalCase,
            globalServerLabel = globalLabel,
            globalPackage = globalPkg,
        )
    }

    private fun extractCustomPackageInput(
        children: List<OptionEditorState>,
        optionName: String,
    ): String? {
        val child = children.firstOrNull { it.name == optionName } ?: return null
        val fromValue = (child.value as? OptionValue.Inputs)?.values?.get("package")
        val raw = fromValue ?: child.inputs.firstOrNull { it.name == "package" }?.value
        return normalizePackageName(raw)
    }
}
