package com.aliothmoon.maafw.ui.settings

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.FolderZip
import androidx.compose.material.icons.outlined.Restore
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.project.ResourceFileManager
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.LocalCardRowBleed
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingRow
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow
import com.aliothmoon.maafw.ui.components.MaaSettingsDividedColumn
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.components.cardRowClickable
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.anchorRevealToken
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken
import com.aliothmoon.maafw.update.AutoDownloadPolicy
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject

/**
 * 资源、配置与更新独立可折叠分区（默认展开）：
 * 内置资源管理、应用自动更新抽屉、配置备份与恢复抽屉、重置全部默认配置（危险红行 + 二次确认弹窗）。
 */
@Composable
internal fun ResourcesConfigUpdateSection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onConfigBackup: (ConfigBackupAction) -> Unit,
) {
    val locked = state.configurationLocked
    val resourceManager: ResourceFileManager = koinInject()
    var showResourceManager by remember { mutableStateOf(false) }
    var showResetConfirm by remember { mutableStateOf(false) }
    var hasBundledUpdateForCustom by remember { mutableStateOf(false) }

    LaunchedEffect(Unit) {
        hasBundledUpdateForCustom = withContext(Dispatchers.IO) {
            runCatching { resourceManager.inspect(verifyHashes = false).hasBundledUpdateForCustom }
                .getOrDefault(false)
        }
    }

    val update = settingsState.update
    val updateSettingsEnabled = !update.downloading
    val autoUpdateSummary = when {
        !update.autoCheckUpdate -> stringResource(R.string.settings_app_auto_update_manual)
        update.autoDownloadPolicy == AutoDownloadPolicy.OFF -> stringResource(R.string.settings_app_auto_update_check)
        update.autoDownloadPolicy == AutoDownloadPolicy.WIFI_ONLY -> stringResource(R.string.settings_auto_download_wifi_only)
        else -> stringResource(R.string.settings_app_auto_update_download)
    }

    var autoUpdateExpanded by rememberSaveable { mutableStateOf(false) }
    val autoUpdateReveal = anchorRevealToken(SettingAnchors.AUTO_CHECK_UPDATE)
        ?: anchorRevealToken(SettingAnchors.AUTO_DOWNLOAD_UPDATE)
    LaunchedEffect(autoUpdateReveal) {
        if (autoUpdateReveal != null) autoUpdateExpanded = true
    }

    var backupExpanded by rememberSaveable { mutableStateOf(false) }
    val backupRevealToken = anchorRevealToken(SettingAnchors.EXPORT_CONFIG)
        ?: anchorRevealToken(SettingAnchors.IMPORT_CONFIG)
        ?: anchorRevealToken(SettingAnchors.IMPORT_SHARE_CODE)
    LaunchedEffect(backupRevealToken) {
        if (backupRevealToken != null) backupExpanded = true
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_resources_config_update),
        revealToken = sectionRevealToken(SettingsSections.BACKUP)
            ?: sectionRevealToken(SettingsSections.UPDATE),
        initialExpanded = true,
    ) {
        MaaSettingNavRow(
            title = stringResource(R.string.home_builtin_resources),
            icon = Icons.Outlined.FolderZip,
            description = if (hasBundledUpdateForCustom) {
                stringResource(R.string.resmgr_entry_desc_custom_update)
            } else {
                null
            },
            info = stringResource(R.string.resmgr_entry_desc),
            onClick = { showResourceManager = true },
        )

        MaaExpandableSettingRow(
            title = stringResource(R.string.settings_app_auto_update),
            expanded = autoUpdateExpanded,
            onExpandedChange = { autoUpdateExpanded = it },
            icon = MaaIcons.Update,
            value = autoUpdateSummary,
        ) {
            MaaSettingsDividedColumn(dividerInset = 0.dp) {
                SettingSearchTarget(SettingAnchors.AUTO_CHECK_UPDATE) {
                    MaaSettingSwitchRow(
                        title = stringResource(R.string.settings_update_auto_check),
                        icon = MaaIcons.Update,
                        checked = update.autoCheckUpdate,
                        enabled = updateSettingsEnabled,
                        onCheckedChange = { onSettingsIntent(SettingsIntent.SetAutoCheckUpdate(it)) },
                    )
                }
                SettingSearchTarget(SettingAnchors.AUTO_DOWNLOAD_UPDATE) {
                    MaaSettingRow(
                        title = stringResource(R.string.settings_update_auto_download),
                        description = stringResource(R.string.settings_update_auto_download_desc),
                        icon = MaaIcons.Download,
                        enabled = update.autoCheckUpdate && updateSettingsEnabled,
                        footer = {
                            MaaSingleChoiceFlow(
                                options = AutoDownloadPolicy.entries.map { it to stringResource(it.labelRes) },
                                selected = update.autoDownloadPolicy,
                                enabled = update.autoCheckUpdate && updateSettingsEnabled,
                                onSelect = { onSettingsIntent(SettingsIntent.SetAutoDownloadPolicy(it)) },
                            )
                        },
                    )
                }
            }
        }

        SettingSearchTarget(SettingAnchors.AUTO_FETCH_ANNOUNCEMENTS) {
            MaaSettingSwitchRow(
                title = stringResource(R.string.settings_announcements_auto_fetch),
                icon = MaaIcons.Announcement,
                info = stringResource(R.string.settings_announcements_auto_fetch_desc),
                checked = settingsState.autoFetchAnnouncements,
                onCheckedChange = { onSettingsIntent(SettingsIntent.SetAutoFetchAnnouncements(it)) },
            )
        }

        MaaExpandableSettingRow(
            title = stringResource(R.string.config_backup_drawer_title),
            expanded = backupExpanded,
            onExpandedChange = { backupExpanded = it },
            icon = MaaIcons.Export,
            value = stringResource(R.string.config_backup_drawer_summary),
        ) {
            Column(modifier = Modifier.fillMaxWidth()) {
                SettingSearchTarget(SettingAnchors.EXPORT_CONFIG) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.config_export_title),
                        icon = MaaIcons.Export,
                        info = stringResource(R.string.config_export_desc),
                        onClick = { onConfigBackup(ConfigBackupAction.Export) },
                    )
                }
                SettingSearchTarget(SettingAnchors.IMPORT_CONFIG) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.config_import_title),
                        icon = MaaIcons.Import,
                        info = stringResource(R.string.config_import_desc),
                        onClick = { onConfigBackup(ConfigBackupAction.Import) },
                    )
                }
                SettingSearchTarget(SettingAnchors.IMPORT_SHARE_CODE) {
                    MaaSettingNavRow(
                        title = stringResource(R.string.config_import_share_code_title),
                        icon = MaaIcons.ShareCode,
                        info = stringResource(R.string.config_import_share_code_desc),
                        onClick = { onConfigBackup(ConfigBackupAction.PasteShareCode) },
                    )
                }
            }
        }

        SettingSearchTarget(SettingAnchors.RESET_ALL_DEFAULTS) {
            DangerSettingActionRow(
                title = stringResource(R.string.settings_reset_all_defaults),
                subtitle = stringResource(R.string.settings_reset_all_defaults_summary),
                icon = Icons.Outlined.Restore,
                onClick = { showResetConfirm = true },
            )
        }
    }

    if (showResourceManager) {
        ResourceManagerDialog(
            locked = locked,
            onRestoreFullBundled = { onIntent(SessionIntent.ReinstallPi) },
            onReportChanged = { report ->
                hasBundledUpdateForCustom = report.hasBundledUpdateForCustom
                onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
                onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
            },
            onDismiss = {
                showResourceManager = false
                onSettingsIntent(SettingsIntent.RefreshAiModelVariants)
                onSettingsIntent(SettingsIntent.RefreshDeviceConfigReport)
            },
        )
    }

    if (showResetConfirm) {
        ResetAllDefaultsConfirmDialog(
            onConfirm = {
                showResetConfirm = false
                onSettingsIntent(SettingsIntent.ResetAllDefaults)
            },
            onDismiss = { showResetConfirm = false },
        )
    }
}

/** 与 `MaaSettingRow` 行高、缩进与出血点击一致的危险操作行，标题与图标使用 `error` 色。 */
@Composable
private fun DangerSettingActionRow(
    title: String,
    subtitle: String,
    icon: ImageVector,
    onClick: () -> Unit,
) {
    val errorColor = MaterialTheme.colorScheme.error
    val subtitleColor = MaterialTheme.colorScheme.onSurfaceVariant
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .cardRowClickable(LocalCardRowBleed.current, onClick = onClick)
            .heightIn(min = MaaDesignTokens.RowHeight.setting)
            .padding(vertical = MaaDesignTokens.Spacing.sm),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        Icon(
            imageVector = icon,
            contentDescription = null,
            tint = errorColor,
            modifier = Modifier.size(MaaDesignTokens.IconSize.rowLeading),
        )
        Column(
            modifier = Modifier.weight(1f),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Text(
                text = title,
                style = MaterialTheme.typography.bodyLarge,
                color = errorColor,
            )
            Text(
                text = subtitle,
                style = MaterialTheme.typography.bodySmall,
                color = subtitleColor,
            )
        }
        Icon(
            imageVector = MaaIcons.KeyboardArrowRight,
            contentDescription = null,
            tint = errorColor.copy(alpha = 0.75f),
            modifier = Modifier.size(MaaDesignTokens.IconSize.md),
        )
    }
}

@Composable
internal fun ResetAllDefaultsConfirmDialog(
    onConfirm: () -> Unit,
    onDismiss: () -> Unit,
) {
    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = { Text(stringResource(R.string.settings_reset_all_defaults_dialog_title)) },
            text = { Text(stringResource(R.string.settings_reset_all_defaults_dialog_body)) },
            confirmButton = {
                TextButton(onClick = onConfirm) {
                    Text(
                        text = stringResource(R.string.settings_reset_all_defaults_confirm),
                        color = MaterialTheme.colorScheme.error,
                    )
                }
            },
            dismissButton = {
                TextButton(onClick = onDismiss) {
                    Text(stringResource(R.string.dialog_cancel))
                }
            },
        )
    }
}
