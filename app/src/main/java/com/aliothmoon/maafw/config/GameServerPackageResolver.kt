package com.aliothmoon.maafw.config

import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.UserConfiguration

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
     * 1. 活跃配置中 `PetitStartApp` 的任务级 `StartApp_Server`（非 `follow_global` 时覆写全局）；
     * 2. 全局选项 `Game_ClientServer`（及其级联 `Game_CustomPackage`）；
     * 3. 向后兼容旧用户方案：未设服务器选项但显式填写了非默认 `StartApp_Package` 时保留该值；
     * 4. 最终回落 [defaultPackage]（官服）。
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

        // 旧配置兼容：若既未选任务级服务器也未设全局服务器，但旧方案显式写入了非默认包名则予以沿用
        if (taskServerCase == null && globalServerCase == null) {
            normalizePackageName(taskCustomPkg)?.let { return it }
        }
        return defaultPackage
    }

    /** 优先返回看门狗实时锁定的活跃包名，其次解析用户配置，最终回落默认包名。 */
    fun resolveActiveTargetPackage(
        watchdogPackage: String?,
        userConfig: UserConfiguration? = null,
        defaultPackage: String = OFFICIAL_GAME_PACKAGE,
    ): String = normalizePackageName(watchdogPackage)
        ?: resolveConfiguredPackage(userConfig, defaultPackage)
}
