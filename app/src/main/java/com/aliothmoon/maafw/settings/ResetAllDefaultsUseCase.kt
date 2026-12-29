package com.aliothmoon.maafw.settings

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.domain.ThemeMode
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.stats.CastCalibrationRepository
import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.withContext
import timber.log.Timber
import java.io.File
import java.io.IOException
import java.nio.file.Files

sealed interface ResetAllDefaultsResult {
    data object Success : ResetAllDefaultsResult
    data object Busy : ResetAllDefaultsResult
    data class Failed(val message: UiText) : ResetAllDefaultsResult
}

/**
 * 「重置全部默认配置」统一用例。
 *
 * 并发与安全不变量：
 * - 运行期间立即拒绝返回 [ResetAllDefaultsResult.Busy]；空闲时在 `RunLauncher.whenIdle` 投递闸门内执行，
 *   防止重置中途与定时任务或浮窗起跑并发读写半重置状态；
 * - 重置全部持久化设置、任务参数覆写、壁纸、语言、抛竿自适应校准、预览悬浮键布局及实机框选校准覆写；
 * - **硬红线**：绝不删除 `account_stats/`、`account_salt.bin`、`fishing_stats/`、`harvest_stats/`、
 *   `overrides/blueprints/`，并保留用户已填 Mirror酱 CDK 与可选 GitHub Token。
 */
class ResetAllDefaultsUseCase(
    private val isRunnerBusy: () -> Boolean,
    private val runUnderIdleGate: suspend (suspend () -> ResetAllDefaultsResult) -> ResetAllDefaultsResult,
    private val appSettings: AppSettingsGateway,
    private val configurationStore: UserConfigurationStore,
    private val clearWallpaper: suspend () -> Unit,
    private val resetLocale: suspend () -> Unit,
    private val piRootProvider: () -> File?,
    private val clearPreviewUiPrefs: () -> Unit,
    private val resetCastCalibration: (File) -> Int = { file -> CastCalibrationRepository.resetAll(file) },
    private val ioDispatcher: CoroutineDispatcher = MaaDispatchers.IO,
) {

    suspend fun execute(): ResetAllDefaultsResult {
        if (isRunnerBusy()) return ResetAllDefaultsResult.Busy

        return runUnderIdleGate {
            // 拿闸门期间可能刚抢到一轮启动，进闸门后再核验一次
            if (isRunnerBusy()) return@runUnderIdleGate ResetAllDefaultsResult.Busy

            try {
                // 1. 清理自定义壁纸文件及关联状态
                clearWallpaper()

                // 2. 原子清空全部 app_settings DataStore 键（保留 Mirror酱 CDK 与可选 GitHub Token）并同步刷新内存流
                appSettings.resetAllDefaults()

                // 3. 重置运行配置聚合根中的外观、全局/控制器/资源/任务选项与历史记忆参数
                configurationStore.update(::resetUserConfiguration)

                // 4. 在 IO 线程清理实机框选校准、抛竿校准缓存与预览悬浮布局
                withContext(ioDispatcher) {
                    piRootProvider()?.let(::resetCalibrationOverrides)
                    clearPreviewUiPrefs()
                }

                // 5. 最后重置语言为跟随系统：若此前选过特定语言，本调用可能触发 Activity 重建，
                //    放在所有落盘完成之后确保状态已完整持久化
                resetLocale()

                ResetAllDefaultsResult.Success
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                Timber.e(e, "ResetAllDefaultsUseCase failed")
                ResetAllDefaultsResult.Failed(
                    uiTextOf(
                        R.string.settings_reset_all_defaults_failed,
                        e.message?.takeIf(String::isNotBlank) ?: e.javaClass.simpleName,
                    ),
                )
            }
        }
    }

    /**
     * 仅清理 `<piRoot>/overrides/` 下的实机框选校准与抛竿自适应缓存：
     * - `<piRoot>/overrides/profiles/` (`*.json`, `*.bak`, `*.tmp`)
     * - `<piRoot>/overrides/default.json` (+ `.bak`)
     * - `<piRoot>/overrides/images/` (`*.png` 及空子目录)
     * - `<piRoot>/overrides/cast_calibration.json` (+ `.bak`)
     *
     * 严格白名单范围，绝不触碰 `<piRoot>/overrides/blueprints/` 与 `<piRoot>/account_salt.bin`。
     */
    private fun resetCalibrationOverrides(piRoot: File) {
        val overridesDir = File(piRoot, AppStorageRegistry.DIR_PI_OVERRIDES)
        if (!overridesDir.isDirectory || Files.isSymbolicLink(overridesDir.toPath())) return

        val profilesDir = File(overridesDir, PROFILES_DIR_NAME)
        deleteMatchingFilesNoSymlink(
            root = profilesDir,
            predicate = { file ->
                val lower = file.name.lowercase()
                lower.endsWith(".json") || lower.endsWith(".bak") || lower.endsWith(".tmp")
            },
            pruneEmptySubdirs = false,
        )

        val rootDefaultJson = File(overridesDir, DEFAULT_PROFILE_FILE_NAME)
        val rootDefaultBackup = AtomicFileStore.backupFileFor(rootDefaultJson)
        if (!Files.isSymbolicLink(rootDefaultJson.toPath()) &&
            (rootDefaultJson.exists() || rootDefaultBackup.exists())
        ) {
            val deleted = AtomicFileStore.deleteWithBackup(rootDefaultJson)
            if (!deleted && (rootDefaultJson.exists() || rootDefaultBackup.exists())) {
                throw IOException("Failed to delete calibration file: ${rootDefaultJson.absolutePath}")
            }
        }

        val imagesDir = File(overridesDir, IMAGES_DIR_NAME)
        deleteMatchingFilesNoSymlink(
            root = imagesDir,
            predicate = { file -> file.name.lowercase().endsWith(".png") },
            pruneEmptySubdirs = true,
        )

        val castCalibrationFile = File(overridesDir, AppStorageRegistry.FILE_CAST_CALIBRATION)
        resetCastCalibration(castCalibrationFile)
    }

    private fun deleteMatchingFilesNoSymlink(
        root: File,
        predicate: (File) -> Boolean,
        pruneEmptySubdirs: Boolean,
    ) {
        if (!root.isDirectory || Files.isSymbolicLink(root.toPath())) return
        val children = root.listFiles() ?: return
        for (child in children) {
            val path = child.toPath()
            if (Files.isSymbolicLink(path)) {
                Timber.w("Skipping symlink during calibration reset: %s", child.absolutePath)
                continue
            }
            if (child.isDirectory) {
                deleteMatchingFilesNoSymlink(child, predicate, pruneEmptySubdirs)
                if (pruneEmptySubdirs && child.listFiles().isNullOrEmpty()) {
                    child.delete()
                }
            } else if (child.isFile && predicate(child)) {
                if (!child.delete() && child.exists()) {
                    throw IOException("Failed to delete calibration file: ${child.absolutePath}")
                }
            }
        }
    }

    companion object {
        const val PREVIEW_UI_PREFS_NAME = "preview_ui_prefs"
        private const val PROFILES_DIR_NAME = "profiles"
        private const val IMAGES_DIR_NAME = "images"
        private const val DEFAULT_PROFILE_FILE_NAME = "default.json"

        /**
         * 保留 `initialized` 与 `welcomeFingerprint` 以避免重新触发首次初始化与欢迎公告，
         * 同时清除所有外观、资源/控制器选择、全局/任务选项覆写及记住的任务参数。
         */
        internal fun resetUserConfiguration(current: UserConfiguration): UserConfiguration =
            current.copy(
                themeMode = ThemeMode.System,
                activeResourceName = null,
                activeControllerName = null,
                globalOptionValues = emptyMap(),
                controllerOptionValues = emptyMap(),
                resourceOptionValues = emptyMap(),
                rememberedTaskOptions = emptyMap(),
                configurations = current.configurations.map { rc ->
                    rc.copy(
                        tasks = rc.tasks.map { task ->
                            task.copy(optionValues = emptyMap())
                        },
                    )
                },
            )
    }
}
