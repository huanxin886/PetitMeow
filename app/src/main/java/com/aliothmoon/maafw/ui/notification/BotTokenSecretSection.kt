package com.aliothmoon.maafw.ui.notification

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.material.icons.outlined.VisibilityOff
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.notification.NotificationIntent
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaFieldLabel
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton

/**
 * 统一 Bot Token Keystore 加密输入区（Telegram / Discord / KOOK 共用）。
 *
 * 与 QQBot / WeChat 保持同等安全约束：绝不向界面回显已保存的明文 Token，仅展示已加密保存徽标及替换/清除入口。
 */
@Composable
internal fun BotTokenSecretField(
    platformId: String,
    label: String,
    hasSavedSecret: Boolean,
    onIntent: (NotificationIntent) -> Unit,
) {
    var draft by remember(platformId) { mutableStateOf("") }
    var visible by remember(platformId) { mutableStateOf(false) }

    Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaFieldLabel(label)
            Surface(
                shape = CircleShape,
                color = if (hasSavedSecret) {
                    MaterialTheme.colorScheme.primaryContainer
                } else {
                    MaterialTheme.colorScheme.surfaceContainerHigh
                },
            ) {
                Text(
                    text = stringResource(
                        if (hasSavedSecret) R.string.bot_secret_status_saved
                        else R.string.bot_secret_status_empty,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = if (hasSavedSecret) {
                        MaterialTheme.colorScheme.onPrimaryContainer
                    } else {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    },
                    modifier = Modifier.padding(
                        horizontal = MaaDesignTokens.Spacing.sm,
                        vertical = MaaDesignTokens.Spacing.xxs,
                    ),
                )
            }
        }
        OutlinedTextField(
            value = draft,
            onValueChange = { draft = it },
            modifier = Modifier.fillMaxWidth(),
            singleLine = true,
            label = {
                Text(
                    stringResource(
                        if (hasSavedSecret) R.string.bot_secret_replace_hint
                        else R.string.bot_secret_input_hint,
                    ),
                )
            },
            visualTransformation = if (visible) {
                VisualTransformation.None
            } else {
                PasswordVisualTransformation()
            },
            trailingIcon = {
                IconButton(onClick = { visible = !visible }) {
                    Icon(
                        imageVector = if (visible) {
                            Icons.Outlined.VisibilityOff
                        } else {
                            Icons.Outlined.Visibility
                        },
                        contentDescription = stringResource(R.string.qqbot_secret_toggle_visibility),
                    )
                }
            },
            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Password),
        )
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            MaaButton(
                enabled = draft.isNotBlank(),
                onClick = {
                    val candidate = draft
                    draft = ""
                    visible = false
                    onIntent(NotificationIntent.SaveBotToken(platformId, candidate))
                },
            ) {
                Text(stringResource(R.string.bot_secret_action_save))
            }
            if (hasSavedSecret) {
                MaaOutlinedButton(
                    onClick = {
                        draft = ""
                        visible = false
                        onIntent(NotificationIntent.ClearBotToken(platformId))
                    },
                ) {
                    Text(stringResource(R.string.bot_secret_action_clear))
                }
            }
        }
    }
}
