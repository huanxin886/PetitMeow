package com.aliothmoon.maafw.ui.notification

import androidx.compose.foundation.BorderStroke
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
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.input.VisualTransformation
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.notification.NotificationIntent
import com.aliothmoon.maafw.notification.NotificationUiState
import com.aliothmoon.maafw.notification.remote.wechat.WeChatSessionPhase
import com.aliothmoon.maafw.notification.toPrefBoolean
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.ITextField
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaFieldLabel
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSwitchRow

/**
 * 微信 ClawBot 渠道配置表单（#681 余项 / #1098 E4）：
 * - API 地址、接收者 ID、Keystore 加密 Bot Token（绝不回显明文）；
 * - 实时脱敏会话状态徽标（未绑定 / 已绑定 / 已暂停 / 换绑中 / 已撤销 / 凭据异常）；
 * - 换绑 / 取消换绑 / 删除绑定控制，后台暂停或切换账号自动退出换绑并保持删除入口可用；
 * - 双向远程指令监听开关（默认关闭，严守零静默联网）。
 */
@Composable
internal fun WeChatClawBotConfigSection(
    state: NotificationUiState,
    onIntent: (NotificationIntent) -> Unit,
) {
    val settings = state.settings
    val session = state.wechatSession
    var tokenDraft by remember { mutableStateOf("") }
    var tokenVisible by remember { mutableStateOf(false) }

    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
    ) {
        // 1. 会话状态徽标 + 脱敏主机/指纹摘要
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            MaaFieldLabel(stringResource(R.string.wechat_session_status_label))
            val (badgeText, badgeContainer, badgeContent) = when (session.phase) {
                WeChatSessionPhase.BOUND -> Triple(
                    stringResource(R.string.wechat_phase_bound),
                    MaterialTheme.colorScheme.primaryContainer,
                    MaterialTheme.colorScheme.onPrimaryContainer,
                )
                WeChatSessionPhase.PAUSED -> Triple(
                    stringResource(R.string.wechat_phase_paused),
                    MaterialTheme.colorScheme.secondaryContainer,
                    MaterialTheme.colorScheme.onSecondaryContainer,
                )
                WeChatSessionPhase.REBINDING -> Triple(
                    stringResource(R.string.wechat_phase_rebinding),
                    MaterialTheme.colorScheme.tertiaryContainer,
                    MaterialTheme.colorScheme.onTertiaryContainer,
                )
                WeChatSessionPhase.REVOKED -> Triple(
                    stringResource(R.string.wechat_phase_revoked),
                    MaterialTheme.colorScheme.errorContainer,
                    MaterialTheme.colorScheme.onErrorContainer,
                )
                WeChatSessionPhase.ERROR -> Triple(
                    stringResource(R.string.wechat_phase_error),
                    MaterialTheme.colorScheme.errorContainer,
                    MaterialTheme.colorScheme.onErrorContainer,
                )
                WeChatSessionPhase.UNBOUND -> Triple(
                    stringResource(R.string.wechat_phase_unbound),
                    MaterialTheme.colorScheme.surfaceContainerHigh,
                    MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Surface(shape = CircleShape, color = badgeContainer) {
                Text(
                    text = badgeText,
                    style = MaterialTheme.typography.labelSmall,
                    color = badgeContent,
                    modifier = Modifier.padding(
                        horizontal = MaaDesignTokens.Spacing.sm,
                        vertical = MaaDesignTokens.Spacing.xxs,
                    ),
                )
            }
        }

        if (session.host.isNotEmpty() || session.tokenFingerprint.isNotEmpty()) {
            val meta = buildList {
                if (session.host.isNotEmpty()) add(session.host)
                if (session.tokenFingerprint.isNotEmpty()) add("#${session.tokenFingerprint}")
            }.joinToString(" · ")
            Text(
                text = meta,
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }

        // 2. ClawBot API Base URL
        ITextField(
            value = settings.wechatApiBaseUrl,
            onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(wechatApiBaseUrl = v) }) },
            label = stringResource(R.string.wechat_label_api_base_url),
            placeholder = "https://clawbot.example.com/api",
        )

        // 3. 绑定接收者 User ID
        ITextField(
            value = settings.wechatOwnerUserId,
            onValueChange = { v -> onIntent(NotificationIntent.UpdateSettings { copy(wechatOwnerUserId = v) }) },
            label = stringResource(R.string.wechat_label_owner_user_id),
            placeholder = stringResource(R.string.wechat_placeholder_owner_user_id),
        )

        // 4. Bot Token（独立 Keystore 加密存储 + 换绑/取消/清除控制）
        val showTokenInput = !session.hasToken || session.rebindActive ||
            session.phase == WeChatSessionPhase.REVOKED ||
            session.phase == WeChatSessionPhase.ERROR
        if (showTokenInput) {
            OutlinedTextField(
                value = tokenDraft,
                onValueChange = { tokenDraft = it },
                modifier = Modifier.fillMaxWidth(),
                singleLine = true,
                label = {
                    Text(
                        stringResource(
                            if (session.hasToken) R.string.wechat_token_rebind_hint
                            else R.string.wechat_token_input_hint,
                        ),
                    )
                },
                visualTransformation = if (tokenVisible) {
                    VisualTransformation.None
                } else {
                    PasswordVisualTransformation()
                },
                trailingIcon = {
                    IconButton(onClick = { tokenVisible = !tokenVisible }) {
                        Icon(
                            imageVector = if (tokenVisible) {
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
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            if (showTokenInput) {
                MaaButton(
                    enabled = tokenDraft.isNotBlank(),
                    onClick = {
                        val candidate = tokenDraft
                        tokenDraft = ""
                        tokenVisible = false
                        onIntent(NotificationIntent.SaveWeChatToken(candidate))
                    },
                ) {
                    Text(stringResource(R.string.wechat_action_save_token))
                }
                if (session.rebindActive) {
                    MaaOutlinedButton(
                        onClick = {
                            tokenDraft = ""
                            onIntent(NotificationIntent.CancelWeChatRebind)
                        },
                    ) {
                        Text(stringResource(R.string.dialog_cancel))
                    }
                }
            } else if (session.phase != WeChatSessionPhase.PAUSED) {
                MaaOutlinedButton(
                    onClick = { onIntent(NotificationIntent.BeginWeChatRebind) },
                ) {
                    Text(stringResource(R.string.wechat_action_rebind))
                }
            }

            if (session.canDeleteBinding) {
                MaaOutlinedButton(
                    onClick = {
                        tokenDraft = ""
                        onIntent(NotificationIntent.ClearWeChatToken)
                    },
                    colors = ButtonDefaults.outlinedButtonColors(
                        contentColor = MaterialTheme.colorScheme.error,
                    ),
                    border = BorderStroke(
                        MaaDesignTokens.Border.selected,
                        MaterialTheme.colorScheme.error.copy(alpha = 0.45f),
                    ),
                ) {
                    Text(stringResource(R.string.wechat_action_clear_token))
                }
            }
        }

        // 5. 双向远程指令监听开关（默认关闭）
        val listenerEnabled = settings.wechatCommandListenerEnabled.toPrefBoolean()
        MaaSwitchRow(
            label = stringResource(R.string.notification_remote_command_listener),
            checked = listenerEnabled,
            onCheckedChange = { v ->
                onIntent(NotificationIntent.UpdateSettings { copy(wechatCommandListenerEnabled = v.toString()) })
            },
        )
        val listenerStatus = when {
            session.listenerRunning -> stringResource(R.string.notification_remote_listener_status_running)
            listenerEnabled -> stringResource(R.string.notification_remote_listener_status_waiting)
            else -> stringResource(R.string.notification_remote_listener_status_off)
        }
        Text(
            text = listenerStatus,
            style = MaterialTheme.typography.labelMedium,
            color = if (session.listenerRunning) {
                MaterialTheme.colorScheme.primary
            } else {
                MaterialTheme.colorScheme.onSurfaceVariant
            },
        )
        Text(
            text = stringResource(R.string.wechat_listener_hint),
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}
