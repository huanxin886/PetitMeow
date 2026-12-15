package com.aliothmoon.maafw.ui.notification

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.material.icons.outlined.VisibilityOff
import androidx.compose.material3.ButtonDefaults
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
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.asString
import com.aliothmoon.maafw.notification.NotificationIntent
import com.aliothmoon.maafw.notification.NotificationUiState
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayPhase
import com.aliothmoon.maafw.notification.qqbot.QqBotGatewayState
import com.aliothmoon.maafw.notification.qqbot.QqBotMarkdownMode
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.ITextField
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaFieldLabel
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.components.MaaSwitchRow

/**
 * QQ 官方 Bot 渠道配置表单（AppID、Keystore 加密 AppSecret、绑定接收者 OpenID、
 * 排版模式、私聊指令监听开关、实时网关状态卡片与 IP 白名单留空指引）。
 */
@Composable
internal fun QqBotConfigSection(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val settings = state.settings
    var secretDraft by remember { mutableStateOf("") }
    var secretVisible by remember { mutableStateOf(false) }

    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // 1. Bot AppID
        ITextField(
            value = settings.qqBotAppId,
            onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qqBotAppId = v) }) },
            label = stringResource(R.string.qqbot_label_appid),
            placeholder = "102000000",
        )

        // 2. Bot AppSecret（独立 Keystore 加密存储，绝不在 UI 回显旧明文）
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                MaaFieldLabel(stringResource(R.string.qqbot_label_appsecret))
                Surface(
                    shape = CircleShape,
                    color = if (state.qqBotHasSecret) {
                        MaterialTheme.colorScheme.primaryContainer
                    } else {
                        MaterialTheme.colorScheme.surfaceContainerHigh
                    },
                ) {
                    Text(
                        text = stringResource(
                            if (state.qqBotHasSecret) R.string.qqbot_secret_status_saved
                            else R.string.qqbot_secret_status_empty,
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = if (state.qqBotHasSecret) {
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
                value = secretDraft,
                onValueChange = { secretDraft = it },
                modifier = Modifier.fillMaxWidth(),
                singleLine = true,
                label = {
                    Text(
                        stringResource(
                            if (state.qqBotHasSecret) R.string.qqbot_secret_replace_hint
                            else R.string.qqbot_secret_input_hint,
                        ),
                    )
                },
                visualTransformation = if (secretVisible) {
                    VisualTransformation.None
                } else {
                    PasswordVisualTransformation()
                },
                trailingIcon = {
                    IconButton(onClick = { secretVisible = !secretVisible }) {
                        Icon(
                            imageVector = if (secretVisible) {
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
                    enabled = secretDraft.isNotBlank(),
                    onClick = {
                        val candidate = secretDraft
                        secretDraft = ""
                        secretVisible = false
                        onIntent(NotificationIntent.SaveQqBotSecret(candidate))
                    },
                ) {
                    Text(stringResource(R.string.qqbot_action_save_secret))
                }
                if (state.qqBotHasSecret) {
                    MaaOutlinedButton(
                        onClick = {
                            secretDraft = ""
                            onIntent(NotificationIntent.ClearQqBotSecret)
                        },
                        colors = ButtonDefaults.outlinedButtonColors(
                            contentColor = MaterialTheme.colorScheme.error,
                        ),
                        border = BorderStroke(
                            MaaDesignTokens.Border.selected,
                            MaterialTheme.colorScheme.error.copy(alpha = 0.45f),
                        ),
                    ) {
                        Text(stringResource(R.string.qqbot_action_clear_secret))
                    }
                }
            }
        }

        // 3. 绑定接收者 OpenID（管理员 ID）
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
            ITextField(
                value = settings.qqBotOwnerOpenId,
                onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(qqBotOwnerOpenId = v) }) },
                label = stringResource(R.string.qqbot_label_receiver_openid),
                placeholder = stringResource(R.string.qqbot_placeholder_receiver_openid),
            )
            Text(
                text = stringResource(R.string.qqbot_desc_receiver_openid),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }

        // 4. 排版模式（原生 Markdown 自动降级 / 纯文本卡片 / 自定义模板 ID）
        val selectedMode = QqBotMarkdownMode.fromWire(settings.qqBotMarkdownMode)
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            MaaFieldLabel(stringResource(R.string.qqbot_label_markdown_mode))
            MaaSingleChoiceFlow(
                options = listOf(
                    QqBotMarkdownMode.AUTO to stringResource(R.string.qqbot_mode_markdown_auto),
                    QqBotMarkdownMode.PLAIN to stringResource(R.string.qqbot_mode_markdown_plain),
                    QqBotMarkdownMode.TEMPLATE to stringResource(R.string.qqbot_mode_markdown_template),
                ),
                selected = selectedMode,
                onSelect = { mode ->
                    onIntent(NotificationIntent.UpdateSettings { copy(qqBotMarkdownMode = mode.wire) })
                },
            )
            AnimatedVisibility(visible = selectedMode == QqBotMarkdownMode.TEMPLATE) {
                ITextField(
                    value = settings.qqBotMarkdownTemplateId,
                    onValueChange = { v ->
                        onIntent(NotificationIntent.UpdateSettings { copy(qqBotMarkdownTemplateId = v) })
                    },
                    label = stringResource(R.string.qqbot_label_template_id),
                    placeholder = stringResource(R.string.notification_placeholder_optional),
                )
            }
        }

        // 5. 私聊指令监听开关（WebSocket 长连接，默认关闭，零静默联网）
        val listenerEnabled = settings.qqBotCommandListenerEnabled.toPrefBoolean()
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            MaaSwitchRow(
                label = stringResource(R.string.qqbot_label_command_listener),
                checked = listenerEnabled,
                onCheckedChange = { checked ->
                    onIntent(
                        NotificationIntent.UpdateSettings {
                            copy(qqBotCommandListenerEnabled = checked.toString())
                        },
                    )
                },
            )
            Text(
                text = stringResource(R.string.qqbot_desc_command_listener),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            QqBotGatewayStatusCard(
                gatewayState = state.qqBotGatewayState,
                listenerEnabled = listenerEnabled,
                onRetry = { onIntent(NotificationIntent.RetryQqBotGateway) },
            )
        }

        // 6. 兼容旧版沙箱域名（默认关闭）
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs)) {
            MaaSwitchRow(
                label = stringResource(R.string.qqbot_label_sandbox),
                checked = settings.qqBotSandbox.toPrefBoolean(),
                onCheckedChange = { checked ->
                    onIntent(NotificationIntent.UpdateSettings { copy(qqBotSandbox = checked.toString()) })
                },
            )
            Text(
                text = stringResource(R.string.qqbot_desc_sandbox),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }

        // 7. IP 白名单留空重要指引卡片
        Surface(
            modifier = Modifier.fillMaxWidth(),
            shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.inner),
            color = MaterialTheme.colorScheme.surfaceContainerLow,
            border = BorderStroke(
                MaaDesignTokens.Separator.thickness,
                MaterialTheme.colorScheme.outlineVariant,
            ),
        ) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
            ) {
                Text(
                    text = stringResource(R.string.qqbot_guide_ip_whitelist_title),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = stringResource(R.string.qqbot_guide_ip_whitelist_body),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

@Composable
private fun QqBotGatewayStatusCard(
    gatewayState: QqBotGatewayState,
    listenerEnabled: Boolean,
    onRetry: () -> Unit,
) {
    val (containerColor, contentColor, statusRes) = when (gatewayState.phase) {
        QqBotGatewayPhase.CONNECTED -> Triple(
            MaterialTheme.colorScheme.primaryContainer,
            MaterialTheme.colorScheme.onPrimaryContainer,
            R.string.qqbot_gateway_status_connected,
        )

        QqBotGatewayPhase.CONNECTING -> Triple(
            MaterialTheme.colorScheme.secondaryContainer,
            MaterialTheme.colorScheme.onSecondaryContainer,
            R.string.qqbot_gateway_status_connecting,
        )

        QqBotGatewayPhase.RECONNECTING -> Triple(
            MaterialTheme.colorScheme.tertiaryContainer,
            MaterialTheme.colorScheme.onTertiaryContainer,
            R.string.qqbot_gateway_status_reconnecting,
        )

        QqBotGatewayPhase.MISSING_CONFIG -> Triple(
            MaterialTheme.colorScheme.secondaryContainer,
            MaterialTheme.colorScheme.onSecondaryContainer,
            R.string.qqbot_gateway_status_missing_config,
        )

        QqBotGatewayPhase.ERROR_STOPPED -> Triple(
            MaterialTheme.colorScheme.errorContainer,
            MaterialTheme.colorScheme.onErrorContainer,
            R.string.qqbot_gateway_status_error_stopped,
        )

        QqBotGatewayPhase.DISABLED -> Triple(
            MaterialTheme.colorScheme.surfaceContainerHigh,
            MaterialTheme.colorScheme.onSurfaceVariant,
            R.string.qqbot_gateway_status_disabled,
        )
    }

    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(MaaDesignTokens.CornerRadius.inner),
        color = containerColor.copy(alpha = 0.72f),
    ) {
        Column(
            modifier = Modifier.padding(MaaDesignTokens.Spacing.sm),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xxs),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(statusRes),
                    style = MaterialTheme.typography.labelLarge,
                    fontWeight = FontWeight.Medium,
                    color = contentColor,
                )
                if (gatewayState.receivedCommands > 0L) {
                    Text(
                        text = stringResource(
                            R.string.qqbot_gateway_handled_cmds_fmt,
                            gatewayState.receivedCommands.toInt(),
                        ),
                        style = MaterialTheme.typography.labelSmall,
                        color = contentColor,
                    )
                }
            }

            if (gatewayState.fgsDegraded && gatewayState.isActiveOrConnecting) {
                Text(
                    text = stringResource(R.string.qqbot_gateway_fgs_degraded_hint),
                    style = MaterialTheme.typography.bodySmall,
                    color = contentColor,
                )
            }

            val errorMsg = gatewayState.lastError.asString()
            if (errorMsg.isNotBlank()) {
                Text(
                    text = errorMsg,
                    style = MaterialTheme.typography.bodySmall,
                    color = contentColor,
                )
            }

            if (listenerEnabled && gatewayState.phase == QqBotGatewayPhase.ERROR_STOPPED) {
                MaaOutlinedButton(onClick = onRetry) {
                    Text(stringResource(R.string.qqbot_action_retry_gateway))
                }
            }
        }
    }
}
