package com.aliothmoon.maafw.ui.home

import android.app.Activity
import android.content.Intent
import android.provider.Settings
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.Build
import androidx.compose.material.icons.outlined.CropFree
import androidx.compose.material.icons.outlined.Link
import androidx.compose.material.icons.outlined.LinkOff
import androidx.compose.material.icons.outlined.LocalFlorist
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.LocalContentColor
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.accessibility.ScreenCaptureSession
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.privileged.PrivilegedServiceState
import com.aliothmoon.maafw.privileged.RemoteAccessCoordinator
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.calibration.CalibrationActivity
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSemanticOutlinedButton

/**
 * 首页底部双排快捷操作区：
 * - 第一排：服务开关（已连接为警示红） + Shizuku 快捷入口（无障碍模式下为无障碍设置 + 录屏授权）；
 * - 第二排：校准模式 + 种花工作台。
 * 窄屏也保持紧凑两列布局并收紧按钮水平内边距，避免首页底部拉成冗长按钮墙。
 */
@Composable
internal fun ServiceActionButtons(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    onOpenFlowerWorkbench: () -> Unit,
) {
    val context = LocalContext.current
    val backend = state.remoteAccess.configuredBackend
    val isArc = MaaTheme.style.isArcFlatLedger

    if (isArc) {
        ArcServiceActionSection(
            state = state,
            onIntent = onIntent,
            onOpenFlowerWorkbench = onOpenFlowerWorkbench,
        )
        return
    }

    val buttonPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm)
    val buttonHeight = MaaDesignTokens.ButtonHeight.prominent

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        if (backend == RemoteBackend.ACCESSIBILITY) {
            // 仅在无障碍模式下注册录屏授权回调，避免 Shizuku/Root 首屏多余挂载
            val projectionLauncher = rememberLauncherForActivityResult(
                contract = ActivityResultContracts.StartActivityForResult(),
            ) { result ->
                if (result.resultCode == Activity.RESULT_OK && result.data != null) {
                    ScreenCaptureSession.storeConsent(result.resultCode, result.data)
                    RemoteAccessCoordinator.refresh()
                    onIntent(SessionIntent.RefreshPermissions)
                    Toast.makeText(context, R.string.accessibility_capture_granted, Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(context, R.string.msg_backend_accessibility_capture_denied, Toast.LENGTH_SHORT).show()
                }
            }
            Text(
                text = stringResource(R.string.backend_accessibility_notice),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                MaaSemanticOutlinedButton(
                    onClick = {
                        val intent = Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                        runCatching { context.startActivity(intent) }
                    },
                    semantic = MaterialTheme.colorScheme.primary,
                    contentAlpha = 1f,
                    borderAlpha = 0.55f,
                    contentPadding = buttonPadding,
                    modifier = Modifier
                        .weight(1f)
                        .height(buttonHeight),
                ) {
                    ActionButtonLabel(
                        text = stringResource(
                            if (state.remoteAccess.accessibilityAvailable) R.string.accessibility_service_ready
                            else R.string.accessibility_open_settings,
                        ),
                    )
                }
                MaaSemanticOutlinedButton(
                    onClick = {
                        runCatching {
                            projectionLauncher.launch(ScreenCaptureSession.createConsentIntent(context))
                        }
                    },
                    semantic = MaterialTheme.colorScheme.secondary,
                    contentAlpha = 1f,
                    borderAlpha = 0.55f,
                    contentPadding = buttonPadding,
                    modifier = Modifier
                        .weight(1f)
                        .height(buttonHeight),
                ) {
                    Icon(
                        imageVector = Icons.AutoMirrored.Outlined.ScreenShare,
                        contentDescription = null,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                    )
                    Box(Modifier.size(MaaDesignTokens.Spacing.xs))
                    ActionButtonLabel(
                        text = stringResource(
                            if (state.remoteAccess.accessibilityGranted) R.string.accessibility_capture_ready
                            else R.string.accessibility_grant_capture,
                        ),
                    )
                }
            }
        } else {
            val connected = state.privilegedServiceConnected
            val connecting = state.privilegedService == PrivilegedServiceState.Connecting
            val semantic = if (connected) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                MaaSemanticOutlinedButton(
                    onClick = { onIntent(SessionIntent.TogglePrivilegedService) },
                    enabled = !connecting,
                    semantic = semantic,
                    contentAlpha = if (connected) 0.86f else 1f,
                    borderAlpha = if (connected) 0.45f else 0.55f,
                    contentPadding = buttonPadding,
                    modifier = Modifier
                        .weight(1f)
                        .height(buttonHeight),
                ) {
                    ServiceToggleButtonContent(connected = connected, connecting = connecting)
                }
                if (backend == RemoteBackend.SHIZUKU) {
                    MaaSemanticOutlinedButton(
                        onClick = { onIntent(SessionIntent.OpenShizuku) },
                        semantic = MaterialTheme.colorScheme.secondary,
                        contentAlpha = 1f,
                        borderAlpha = 0.55f,
                        contentPadding = buttonPadding,
                        modifier = Modifier
                            .weight(1f)
                            .height(buttonHeight),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Build,
                            contentDescription = null,
                            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                        )
                        Box(Modifier.size(MaaDesignTokens.Spacing.xs))
                        ActionButtonLabel(text = stringResource(R.string.permission_open_shizuku))
                    }
                }
            }
        }

        // 第二排：校准模式 + 种花工作台（并排双列）
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaSemanticOutlinedButton(
                onClick = { CalibrationActivity.launch(context) },
                semantic = MaterialTheme.colorScheme.tertiary,
                contentAlpha = 1f,
                borderAlpha = 0.55f,
                contentPadding = buttonPadding,
                modifier = Modifier
                    .weight(1f)
                    .height(buttonHeight),
            ) {
                Icon(
                    imageVector = Icons.Outlined.CropFree,
                    contentDescription = null,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                )
                Box(Modifier.size(MaaDesignTokens.Spacing.xs))
                ActionButtonLabel(text = stringResource(R.string.overlay_calibration))
            }
            MaaSemanticOutlinedButton(
                onClick = onOpenFlowerWorkbench,
                semantic = MaterialTheme.colorScheme.primary,
                contentAlpha = 1f,
                borderAlpha = 0.55f,
                contentPadding = buttonPadding,
                modifier = Modifier
                    .weight(1f)
                    .height(buttonHeight),
            ) {
                Icon(
                    imageVector = Icons.Outlined.LocalFlorist,
                    contentDescription = null,
                    modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
                )
                Box(Modifier.size(MaaDesignTokens.Spacing.xs))
                ActionButtonLabel(text = stringResource(R.string.home_action_flower_workbench))
            }
        }
    }
}

/** Arc 风格双排操作区：保持单排主操作清晰层级，同时与默认风格维持一致的两列快捷排布 */
@Composable
private fun ArcServiceActionSection(
    state: SessionUiState,
    onIntent: (SessionIntent) -> Unit,
    onOpenFlowerWorkbench: () -> Unit,
) {
    val context = LocalContext.current
    val backend = state.remoteAccess.configuredBackend
    val scheme = MaterialTheme.colorScheme
    val buttonPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm)
    val primaryHeight = 48.dp
    val secondaryHeight = 44.dp

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
        if (backend == RemoteBackend.ACCESSIBILITY) {
            val projectionLauncher = rememberLauncherForActivityResult(
                contract = ActivityResultContracts.StartActivityForResult(),
            ) { result ->
                if (result.resultCode == Activity.RESULT_OK && result.data != null) {
                    ScreenCaptureSession.storeConsent(result.resultCode, result.data)
                    RemoteAccessCoordinator.refresh()
                    onIntent(SessionIntent.RefreshPermissions)
                    Toast.makeText(context, R.string.accessibility_capture_granted, Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(context, R.string.msg_backend_accessibility_capture_denied, Toast.LENGTH_SHORT).show()
                }
            }
            Text(
                text = stringResource(R.string.backend_accessibility_notice),
                style = MaterialTheme.typography.bodySmall,
                color = scheme.onSurfaceVariant,
            )
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                MaaButton(
                    onClick = {
                        val intent = Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)
                            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
                        runCatching { context.startActivity(intent) }
                    },
                    contentPadding = buttonPadding,
                    modifier = Modifier
                        .weight(1f)
                        .height(primaryHeight),
                ) {
                    ActionButtonLabel(
                        text = stringResource(
                            if (state.remoteAccess.accessibilityAvailable) R.string.accessibility_service_ready
                            else R.string.accessibility_open_settings,
                        ),
                    )
                }
                ArcSecondaryActionButton(
                    icon = Icons.AutoMirrored.Outlined.ScreenShare,
                    label = stringResource(
                        if (state.remoteAccess.accessibilityGranted) R.string.accessibility_capture_ready
                        else R.string.accessibility_grant_capture,
                    ),
                    contentColor = scheme.onSurface,
                    onClick = {
                        runCatching {
                            projectionLauncher.launch(ScreenCaptureSession.createConsentIntent(context))
                        }
                    },
                    modifier = Modifier
                        .weight(1f)
                        .height(primaryHeight),
                )
            }
        } else {
            val connected = state.privilegedServiceConnected
            val connecting = state.privilegedService == PrivilegedServiceState.Connecting
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                if (connected) {
                    MaaSemanticOutlinedButton(
                        onClick = { onIntent(SessionIntent.TogglePrivilegedService) },
                        enabled = !connecting,
                        semantic = scheme.error,
                        contentAlpha = 0.9f,
                        borderAlpha = 0.5f,
                        contentPadding = buttonPadding,
                        modifier = Modifier
                            .weight(1f)
                            .height(primaryHeight),
                    ) {
                        ServiceToggleButtonContent(connected = true, connecting = connecting)
                    }
                } else {
                    MaaButton(
                        onClick = { onIntent(SessionIntent.TogglePrivilegedService) },
                        enabled = !connecting,
                        contentPadding = buttonPadding,
                        modifier = Modifier
                            .weight(1f)
                            .height(primaryHeight),
                    ) {
                        ServiceToggleButtonContent(connected = false, connecting = connecting)
                    }
                }
                if (backend == RemoteBackend.SHIZUKU) {
                    ArcSecondaryActionButton(
                        icon = Icons.Outlined.Build,
                        label = stringResource(R.string.permission_open_shizuku),
                        contentColor = scheme.onSurface,
                        onClick = { onIntent(SessionIntent.OpenShizuku) },
                        modifier = Modifier
                            .weight(1f)
                            .height(primaryHeight),
                    )
                }
            }
        }

        // 第二排：校准模式 + 种花工作台
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            ArcSecondaryActionButton(
                icon = Icons.Outlined.CropFree,
                label = stringResource(R.string.overlay_calibration),
                contentColor = scheme.onSurface,
                onClick = { CalibrationActivity.launch(context) },
                modifier = Modifier
                    .weight(1f)
                    .height(secondaryHeight),
            )
            ArcSecondaryActionButton(
                icon = Icons.Outlined.LocalFlorist,
                label = stringResource(R.string.home_action_flower_workbench),
                contentColor = scheme.onSurface,
                onClick = onOpenFlowerWorkbench,
                modifier = Modifier
                    .weight(1f)
                    .height(secondaryHeight),
            )
        }
    }
}

@Composable
private fun ServiceToggleButtonContent(
    connected: Boolean,
    connecting: Boolean,
) {
    if (connecting) {
        CircularProgressIndicator(
            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
            strokeWidth = MaaDesignTokens.Border.marker,
            color = LocalContentColor.current,
        )
    } else {
        Icon(
            imageVector = if (connected) Icons.Outlined.LinkOff else Icons.Outlined.Link,
            contentDescription = null,
            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
        )
    }
    Box(Modifier.size(MaaDesignTokens.Spacing.xs))
    ActionButtonLabel(
        text = stringResource(
            if (connected) R.string.home_service_disconnect else R.string.home_service_connect,
        ),
    )
}

@Composable
private fun ActionButtonLabel(text: String) {
    Text(
        text = text,
        style = MaterialTheme.typography.labelLarge,
        fontWeight = FontWeight.Medium,
        maxLines = 1,
        overflow = TextOverflow.Ellipsis,
    )
}

@Composable
private fun ArcSecondaryActionButton(
    icon: ImageVector,
    label: String,
    contentColor: Color,
    onClick: () -> Unit,
    modifier: Modifier = Modifier,
) {
    MaaOutlinedButton(
        onClick = onClick,
        colors = ButtonDefaults.outlinedButtonColors(contentColor = contentColor),
        contentPadding = PaddingValues(horizontal = MaaDesignTokens.Spacing.sm),
        modifier = modifier,
    ) {
        Icon(
            imageVector = icon,
            contentDescription = null,
            modifier = Modifier.size(MaaDesignTokens.IconSize.sm),
        )
        Box(Modifier.size(MaaDesignTokens.Spacing.xs))
        ActionButtonLabel(text = label)
    }
}
