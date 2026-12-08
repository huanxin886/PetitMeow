package com.aliothmoon.maafw.ui.settings

import android.app.Activity
import android.content.Intent
import android.provider.Settings
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.CropFree
import androidx.compose.material.icons.outlined.FolderZip
import androidx.compose.material.icons.outlined.Restore
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.ui.calibration.CalibrationActivity
import com.aliothmoon.maafw.privileged.RemoteAccessCoordinator
import com.aliothmoon.maafw.project.PiInstallCoordinator
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ResourcePackManager
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import java.util.Locale
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingRow
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.koin.compose.koinInject

/** 无障碍模式说明与 MediaProjection / 系统无障碍快捷授权条（供设置页复用） */
@Composable
internal fun AccessibilityBackendFooter() {
    val context = LocalContext.current
    val accessibilityConnected by AccessibilityHelperService.isConnected.collectAsStateWithLifecycle()
    val captureConsent by ScreenCaptureSession.hasConsent.collectAsStateWithLifecycle()

    val projectionLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.StartActivityForResult(),
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK && result.data != null) {
            ScreenCaptureSession.storeConsent(result.resultCode, result.data)
            RemoteAccessCoordinator.refresh()
            Toast.makeText(context, R.string.accessibility_capture_granted, Toast.LENGTH_SHORT).show()
        } else {
            Toast.makeText(context, R.string.msg_backend_accessibility_capture_denied, Toast.LENGTH_SHORT).show()
        }
    }

    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = MaaDesignTokens.Spacing.xs),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Text(
            text = stringResource(R.string.backend_accessibility_notice),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaOutlinedButton(
                onClick = {
                    val intent = Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                        .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                    runCatching { context.startActivity(intent) }
                },
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = stringResource(
                        if (accessibilityConnected) R.string.accessibility_service_ready
                        else R.string.accessibility_open_settings,
                    ),
                    maxLines = 1,
                    style = MaterialTheme.typography.labelMedium,
                )
            }
            MaaOutlinedButton(
                onClick = {
                    runCatching {
                        projectionLauncher.launch(ScreenCaptureSession.createConsentIntent(context))
                    }
                },
                modifier = Modifier.weight(1f),
            ) {
                Text(
                    text = stringResource(
                        if (captureConsent) R.string.accessibility_capture_ready
                        else R.string.accessibility_grant_capture,
                    ),
                    maxLines = 1,
                    style = MaterialTheme.typography.labelMedium,
                )
            }
        }
    }
}

/**
 * PetitMeow 专属设置分区：
 * - 本地资源包 `resource.zip` 热导入 / 恢复内置资源包（严格保留 `overrides/`）
 * - 实机框选 / 采图校准模式
 */
@Composable
internal fun PetitToolsSection(
    locked: Boolean,
    onRestoreBundled: () -> Unit,
    onOpenFishingStats: () -> Unit = {},
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val piCoordinator: PiInstallCoordinator = koinInject()
    val projectRepository: ProjectRepository = koinInject()
    val fishingStats by FishingStatsBus.state.collectAsStateWithLifecycle()
    val todayCatches = remember(fishingStats) {
        fishingStats.days[serverGameDayKey(System.currentTimeMillis())]?.catches ?: 0
    }

    // 避免切到设置页首帧在主线程同步读外部存储
    var isCustomPack by remember { mutableStateOf(false) }
    var importing by remember { mutableStateOf(false) }
    LaunchedEffect(Unit) {
        isCustomPack = withContext(Dispatchers.IO) {
            ResourcePackManager.isCustomPackInstalled()
        }
    }

    val importPackLauncher = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument(),
    ) { uri ->
        if (uri == null || importing) return@rememberLauncherForActivityResult
        importing = true
        scope.launch {
            val result = withContext(Dispatchers.IO) {
                runCatching {
                    ResourcePackManager.importFromUri(context, uri, BuildConfig.VERSION_CODE)
                }
            }
            result.fold(
                onSuccess = { info ->
                    piCoordinator.notifyCustomImported()
                    projectRepository.reload()
                    isCustomPack = true
                    Toast.makeText(
                        context,
                        context.getString(R.string.settings_respack_import_success, info.fileCount),
                        Toast.LENGTH_LONG,
                    ).show()
                },
                onFailure = { err ->
                    Toast.makeText(
                        context,
                        context.getString(R.string.settings_respack_import_failed, err.message.orEmpty()),
                        Toast.LENGTH_LONG,
                    ).show()
                },
            )
            importing = false
        }
    }

    MaaSettingsSection(title = stringResource(R.string.settings_petit_section)) {
        MaaSettingNavRow(
            title = stringResource(R.string.fishing_stats_entry_title),
            icon = MaaIcons.Telemetry,
            description = if (fishingStats.totalCatches > 0) {
                stringResource(
                    R.string.fishing_stats_settings_summary,
                    todayCatches,
                    fishingStats.totalCatches,
                    String.format(Locale.US, "%.1f", fishingStats.estimatedCatchesPerHour),
                )
            } else {
                stringResource(R.string.fishing_stats_entry_desc)
            },
            onClick = onOpenFishingStats,
        )
        MaaSettingNavRow(
            title = stringResource(R.string.settings_calibration_mode),
            icon = Icons.Outlined.CropFree,
            info = stringResource(R.string.settings_calibration_mode_desc),
            onClick = { CalibrationActivity.launch(context) },
        )
        MaaSettingNavRow(
            title = stringResource(R.string.settings_respack_import),
            icon = Icons.Outlined.FolderZip,
            info = stringResource(
                if (isCustomPack) R.string.settings_respack_source_custom
                else R.string.settings_respack_source_bundled,
            ),
            enabled = !locked && !importing,
            onClick = { importPackLauncher.launch(arrayOf("application/zip", "application/octet-stream")) },
        )
        MaaSettingNavRow(
            title = stringResource(R.string.settings_respack_restore),
            icon = Icons.Outlined.Restore,
            info = stringResource(R.string.settings_respack_restore_desc),
            enabled = !locked && !importing,
            onClick = {
                isCustomPack = false
                onRestoreBundled()
            },
        )
        MaaSettingRow(
            title = stringResource(R.string.settings_volume_estop),
            icon = Icons.AutoMirrored.Outlined.ScreenShare,
            info = stringResource(R.string.settings_volume_estop_desc),
        )
    }
}
