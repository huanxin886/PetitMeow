package com.aliothmoon.maafw.ui.settings

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.OpaqueTheme

/**
 * 关闭后台模式（切换至前台模式）前的分辨率风险警告弹窗。
 *
 * 复用 [NeverPromptCheckboxRow] 保持与设备配置风险弹窗一致的「永不提示」勾选样式。
 */
@Composable
internal fun ForegroundModeWarningDialog(
    onConfirm: (suppressFutureWarnings: Boolean) -> Unit,
    onDismiss: () -> Unit,
) {
    var suppressChecked by rememberSaveable { mutableStateOf(false) }

    OpaqueTheme {
        val colorScheme = MaterialTheme.colorScheme
        AlertDialog(
            onDismissRequest = onDismiss,
            title = {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.WarningAmber,
                        contentDescription = null,
                        tint = colorScheme.error,
                        modifier = Modifier.size(MaaDesignTokens.IconSize.md),
                    )
                    Text(
                        text = stringResource(R.string.foreground_mode_warning_title),
                        style = MaterialTheme.typography.titleMedium,
                        color = colorScheme.onSurface,
                    )
                }
            },
            text = {
                Column(
                    modifier = Modifier.fillMaxWidth(),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
                ) {
                    Text(
                        text = stringResource(R.string.foreground_mode_warning_message),
                        style = MaterialTheme.typography.bodyMedium,
                        color = colorScheme.onSurface,
                    )
                    NeverPromptCheckboxRow(
                        checked = suppressChecked,
                        onCheckedChange = { suppressChecked = it },
                        label = stringResource(R.string.foreground_mode_warning_never_prompt),
                    )
                }
            },
            dismissButton = {
                TextButton(onClick = onDismiss) {
                    Text(text = stringResource(R.string.foreground_mode_warning_keep_background))
                }
            },
            confirmButton = {
                TextButton(onClick = { onConfirm(suppressChecked) }) {
                    Text(
                        text = stringResource(R.string.foreground_mode_warning_confirm_switch),
                        color = colorScheme.error,
                    )
                }
            },
        )
    }
}
