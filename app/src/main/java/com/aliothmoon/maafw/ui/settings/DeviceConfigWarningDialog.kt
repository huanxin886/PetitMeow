package com.aliothmoon.maafw.ui.settings

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.selection.toggleable
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.ErrorOutline
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.DeviceConfigTier
import com.aliothmoon.maafw.session.DeviceConfigWarningUiState
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.theme.cardBorderOf
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaPressIndication
import com.aliothmoon.maafw.ui.components.MaaToneBadge

private val WarningDialogCorner = 24.dp
private val WarningDialogMaxWidth = 440.dp
private const val WarningDialogWidthFraction = 0.90f
private const val WarningDialogMaxHeightFraction = 0.80f
private val WarningDialogMinHeight = 280.dp
private val WarningButtonHeight = 44.dp
private val WarningButtonCorner = 12.dp
private val WarningScrimColor = Color.Black.copy(alpha = 0.62f)

/**
 * 主界面（Activity 宿主）启动任务前的设备配置风险警告弹窗。
 */
@Composable
internal fun DeviceConfigWarningDialog(
    warning: DeviceConfigWarningUiState,
    onConfirm: (suppressFutureWarnings: Boolean) -> Unit,
    onDismiss: () -> Unit,
) {
    var suppressChecked by rememberSaveable(warning.report.tier) { mutableStateOf(false) }

    OpaqueTheme {
        val colorScheme = MaterialTheme.colorScheme
        val isDark = colorScheme.surface.luminance() < 0.5f
        val cardColor = if (isDark) colorScheme.surfaceContainerHigh else colorScheme.surfaceContainerLowest
        val dividerColor = dialogSubtleDividerColor()
        val isUnusable = warning.report.tier == DeviceConfigTier.UNUSABLE
        val tone = deviceTierTone(warning.report.tier)

        Dialog(
            onDismissRequest = onDismiss,
            properties = DialogProperties(
                usePlatformDefaultWidth = false,
                decorFitsSystemWindows = false,
            ),
        ) {
            Box(modifier = Modifier.fillMaxSize()) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .background(WarningScrimColor)
                        .clickable(
                            interactionSource = remember { MutableInteractionSource() },
                            indication = null,
                            onClick = onDismiss,
                        ),
                )
                BoxWithConstraints(
                    modifier = Modifier
                        .fillMaxSize()
                        .systemBarsPadding(),
                    contentAlignment = Alignment.Center,
                ) {
                    val maxDialogHeight = (maxHeight * WarningDialogMaxHeightFraction)
                        .coerceAtLeast(WarningDialogMinHeight)
                    Surface(
                        modifier = Modifier
                            .fillMaxWidth(WarningDialogWidthFraction)
                            .widthIn(max = WarningDialogMaxWidth)
                            .heightIn(max = maxDialogHeight),
                        shape = RoundedCornerShape(WarningDialogCorner),
                        color = cardColor,
                        tonalElevation = 0.dp,
                        shadowElevation = if (isDark) 20.dp else 16.dp,
                    ) {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 20.dp, vertical = 18.dp),
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                Icon(
                                    imageVector = if (isUnusable) {
                                        Icons.Outlined.ErrorOutline
                                    } else {
                                        Icons.Outlined.WarningAmber
                                    },
                                    contentDescription = null,
                                    tint = tone.content,
                                    modifier = Modifier.size(MaaDesignTokens.IconSize.rowLeading),
                                )
                                Text(
                                    text = stringResource(
                                        if (isUnusable) {
                                            R.string.device_warning_dialog_title_unusable
                                        } else {
                                            R.string.device_warning_dialog_title_issues
                                        },
                                    ),
                                    style = MaterialTheme.typography.titleMedium.copy(fontWeight = FontWeight.Bold),
                                    color = colorScheme.onSurface,
                                    modifier = Modifier.weight(1f),
                                )
                            }

                            Spacer(Modifier.height(10.dp))
                            MaaToneBadge(
                                text = deviceTierLabel(warning.report.tier),
                                tone = tone,
                            )

                            Spacer(Modifier.height(10.dp))
                            Text(
                                text = stringResource(
                                    R.string.device_warning_dialog_subtitle,
                                    deviceTierLabel(warning.report.tier),
                                ),
                                style = MaterialTheme.typography.bodySmall,
                                color = colorScheme.onSurfaceVariant,
                            )

                            Spacer(Modifier.height(10.dp))
                            Column(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .weight(1f, fill = false)
                                    .verticalScroll(rememberScrollState()),
                                verticalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                warning.report.issues.forEach { issue ->
                                    DeviceIssueBulletRow(issue = issue, snapshot = warning.report.snapshot)
                                }
                            }

                            Spacer(Modifier.height(12.dp))
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(1.dp)
                                    .background(dividerColor),
                            )
                            Spacer(Modifier.height(10.dp))

                            NeverPromptCheckboxRow(
                                checked = suppressChecked,
                                onCheckedChange = { suppressChecked = it },
                            )

                            Spacer(Modifier.height(12.dp))
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                MaaOutlinedButton(
                                    onClick = onDismiss,
                                    shape = RoundedCornerShape(WarningButtonCorner),
                                    border = BorderStroke(
                                        1.dp,
                                        colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.30f else 0.26f),
                                    ),
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(WarningButtonHeight),
                                ) {
                                    Text(
                                        text = stringResource(R.string.dialog_cancel),
                                        style = MaterialTheme.typography.labelLarge,
                                        maxLines = 1,
                                    )
                                }
                                MaaButton(
                                    onClick = { onConfirm(suppressChecked) },
                                    shape = RoundedCornerShape(WarningButtonCorner),
                                    colors = if (isUnusable) {
                                        ButtonDefaults.buttonColors(
                                            containerColor = colorScheme.error,
                                            contentColor = colorScheme.onError,
                                        )
                                    } else {
                                        ButtonDefaults.buttonColors(
                                            containerColor = colorScheme.primary,
                                            contentColor = colorScheme.onPrimary,
                                        )
                                    },
                                    modifier = Modifier
                                        .weight(1f)
                                        .height(WarningButtonHeight),
                                ) {
                                    Text(
                                        text = stringResource(R.string.precheck_start_anyway),
                                        style = MaterialTheme.typography.labelLarge,
                                        maxLines = 1,
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

/**
 * 悬浮控制面板（`FloatingX` `FxScopeType.SYSTEM`）专用内嵌遮罩警告卡。
 *
 * 严禁使用 `Dialog` / `AlertDialog`（系统悬浮窗无 Activity Window Token 会触发 `BadTokenException`），
 * 直接在面板根 `Surface` 内铺设半透明遮罩层与居中卡片。
 */
@Composable
internal fun DeviceConfigWarningOverlayCard(
    warning: DeviceConfigWarningUiState,
    onConfirm: (suppressFutureWarnings: Boolean) -> Unit,
    onDismiss: () -> Unit,
    modifier: Modifier = Modifier,
) {
    var suppressChecked by rememberSaveable(warning.report.tier) { mutableStateOf(false) }
    val colorScheme = MaterialTheme.colorScheme
    val isDark = colorScheme.surface.luminance() < 0.5f
    val cardColor = if (isDark) colorScheme.surfaceContainerHigh else colorScheme.surfaceContainerLowest
    val dividerColor = dialogSubtleDividerColor()
    val isUnusable = warning.report.tier == DeviceConfigTier.UNUSABLE
    val tone = deviceTierTone(warning.report.tier)
    val cardShape = RoundedCornerShape(16.dp)

    Box(
        modifier = modifier
            .fillMaxSize()
            .background(WarningScrimColor)
            .clickable(
                interactionSource = remember { MutableInteractionSource() },
                indication = null,
                onClick = {},
            )
            .padding(12.dp),
        contentAlignment = Alignment.Center,
    ) {
        Surface(
            modifier = Modifier
                .fillMaxWidth()
                .widthIn(max = 380.dp)
                .clip(cardShape),
            shape = cardShape,
            color = cardColor,
            border = cardBorderOf(colorScheme, MaaTheme.style),
            shadowElevation = 8.dp,
        ) {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 14.dp, vertical = 12.dp),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Icon(
                        imageVector = if (isUnusable) {
                            Icons.Outlined.ErrorOutline
                        } else {
                            Icons.Outlined.WarningAmber
                        },
                        contentDescription = null,
                        tint = tone.content,
                        modifier = Modifier.size(18.dp),
                    )
                    Text(
                        text = stringResource(
                            if (isUnusable) {
                                R.string.device_warning_dialog_title_unusable
                            } else {
                                R.string.device_warning_dialog_title_issues
                            },
                        ),
                        style = MaterialTheme.typography.titleSmall.copy(fontWeight = FontWeight.Bold),
                        color = colorScheme.onSurface,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                }

                Spacer(Modifier.height(6.dp))
                MaaToneBadge(
                    text = deviceTierLabel(warning.report.tier),
                    tone = tone,
                )

                Spacer(Modifier.height(8.dp))
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .weight(1f, fill = false)
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    warning.report.issues.forEach { issue ->
                        DeviceIssueBulletRow(issue = issue, snapshot = warning.report.snapshot)
                    }
                }

                Spacer(Modifier.height(8.dp))
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(1.dp)
                        .background(dividerColor),
                )
                Spacer(Modifier.height(8.dp))

                NeverPromptCheckboxRow(
                    checked = suppressChecked,
                    onCheckedChange = { suppressChecked = it },
                )

                Spacer(Modifier.height(10.dp))
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    MaaOutlinedButton(
                        onClick = onDismiss,
                        shape = RoundedCornerShape(10.dp),
                        border = BorderStroke(
                            1.dp,
                            colorScheme.onSurfaceVariant.copy(alpha = if (isDark) 0.30f else 0.26f),
                        ),
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(
                            text = stringResource(R.string.dialog_cancel),
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                        )
                    }
                    MaaButton(
                        onClick = { onConfirm(suppressChecked) },
                        shape = RoundedCornerShape(10.dp),
                        colors = if (isUnusable) {
                            ButtonDefaults.buttonColors(
                                containerColor = colorScheme.error,
                                contentColor = colorScheme.onError,
                            )
                        } else {
                            ButtonDefaults.buttonColors(
                                containerColor = colorScheme.primary,
                                contentColor = colorScheme.onPrimary,
                            )
                        },
                        modifier = Modifier.weight(1f),
                    ) {
                        Text(
                            text = stringResource(R.string.precheck_start_anyway),
                            style = MaterialTheme.typography.labelMedium,
                            maxLines = 1,
                        )
                    }
                }
            }
        }
    }
}

@Composable
internal fun NeverPromptCheckboxRow(
    checked: Boolean,
    onCheckedChange: (Boolean) -> Unit,
    label: String = stringResource(R.string.device_warning_never_prompt),
) {
    val colorScheme = MaterialTheme.colorScheme
    val rowShape = RoundedCornerShape(8.dp)
    val boxShape = RoundedCornerShape(4.dp)

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .heightIn(min = 34.dp)
            .clip(rowShape)
            .toggleable(
                value = checked,
                role = Role.Checkbox,
                interactionSource = null,
                indication = MaaPressIndication(rowShape),
                onValueChange = onCheckedChange,
            )
            .padding(vertical = 4.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(10.dp),
    ) {
        Box(
            modifier = Modifier
                .size(20.dp)
                .clip(boxShape)
                .background(if (checked) colorScheme.primary else Color.Transparent)
                .border(
                    width = 1.5.dp,
                    color = if (checked) colorScheme.primary else colorScheme.onSurfaceVariant.copy(alpha = 0.65f),
                    shape = boxShape,
                ),
            contentAlignment = Alignment.Center,
        ) {
            if (checked) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    tint = colorScheme.onPrimary,
                    modifier = Modifier.size(14.dp),
                )
            }
        }
        Text(
            text = label,
            style = MaterialTheme.typography.bodySmall,
            color = colorScheme.onSurface,
            modifier = Modifier.weight(1f),
        )
    }
}
