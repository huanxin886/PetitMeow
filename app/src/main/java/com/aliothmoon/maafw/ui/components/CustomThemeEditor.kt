package com.aliothmoon.maafw.ui.components

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Restore
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.ThemeMode
import com.aliothmoon.maafw.theme.CustomThemeConfig
import com.aliothmoon.maafw.theme.MaaDesignTokens

/**
 * 自定义主题参数面板（选中 [com.aliothmoon.maafw.theme.ThemeStyle.CUSTOM] 时在主题风格抽屉内展开）：
 * 支持修改主题色、强调色、背景色（自动匹配当前亮/暗模式并支持手动输入 HEX）、
 * 卡片圆角、卡片表面风格（描边卡片 / 平铺色阶）、边框透明度与等宽数字。
 */
@Composable
fun CustomThemeEditor(
    config: CustomThemeConfig,
    themeMode: ThemeMode,
    onConfigChange: (CustomThemeConfig) -> Unit,
    modifier: Modifier = Modifier,
) {
    val systemDark = isSystemInDarkTheme()
    val isDark = when (themeMode) {
        ThemeMode.System -> systemDark
        ThemeMode.Light -> false
        ThemeMode.Dark, ThemeMode.PureDark -> true
    }

    Surface(
        modifier = modifier.fillMaxWidth(),
        shape = RoundedCornerShape(12.dp),
        color = MaterialTheme.colorScheme.surfaceContainerLow,
        border = BorderStroke(
            MaaDesignTokens.Separator.thickness,
            MaterialTheme.colorScheme.outline.copy(alpha = 0.45f),
        ),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(MaaDesignTokens.Spacing.md),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.custom_theme_editor_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                TextButton(onClick = { onConfigChange(CustomThemeConfig.Default) }) {
                    Icon(
                        imageVector = Icons.Outlined.Restore,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.width(4.dp))
                    Text(text = stringResource(R.string.custom_theme_reset))
                }
            }

            // 1. 主题色（Primary）
            ColorSwatchEditorRow(
                label = stringResource(R.string.custom_theme_primary_label),
                currentHex = config.primaryHex,
                swatches = CustomThemeConfig.PrimarySwatches,
                onHexSelected = { onConfigChange(config.copy(primaryHex = it)) },
            )

            // 2. 强调色（Accent）
            ColorSwatchEditorRow(
                label = stringResource(R.string.custom_theme_accent_label),
                currentHex = config.accentHex,
                swatches = CustomThemeConfig.AccentSwatches,
                onHexSelected = { onConfigChange(config.copy(accentHex = it)) },
            )

            // 3. 背景色（根据当前亮/暗模式编辑对应背景色，也可在两套间切换）
            ColorSwatchEditorRow(
                label = stringResource(
                    if (isDark) R.string.custom_theme_bg_dark_label else R.string.custom_theme_bg_light_label,
                ),
                currentHex = if (isDark) config.darkBackgroundHex else config.lightBackgroundHex,
                swatches = if (isDark) {
                    CustomThemeConfig.DarkBackgroundSwatches
                } else {
                    CustomThemeConfig.LightBackgroundSwatches
                },
                onHexSelected = { hex ->
                    onConfigChange(
                        if (isDark) config.copy(darkBackgroundHex = hex) else config.copy(lightBackgroundHex = hex),
                    )
                },
            )

            // 4. 卡片圆角
            MaaValueSlider(
                label = stringResource(R.string.custom_theme_corner_radius_label),
                value = config.cardCornerRadiusDp,
                range = CustomThemeConfig.MIN_CORNER_DP..CustomThemeConfig.MAX_CORNER_DP,
                valueText = { "${it} dp" },
                onValueCommit = { onConfigChange(config.copy(cardCornerRadiusDp = it)) },
            )

            // 5. 卡片表面风格（描边卡片 vs 平铺色阶）
            MaaSettingSwitchRow(
                title = stringResource(R.string.custom_theme_flat_surface_title),
                description = stringResource(R.string.custom_theme_flat_surface_desc),
                checked = config.flatLedgerSurface,
                onCheckedChange = { onConfigChange(config.copy(flatLedgerSurface = it)) },
            )

            // 6. 描边透明度（仅描边卡片模式生效）
            if (!config.flatLedgerSurface) {
                MaaValueSlider(
                    label = stringResource(R.string.custom_theme_border_alpha_label),
                    value = config.cardBorderAlphaPct,
                    range = 0..100,
                    valueText = { "$it%" },
                    onValueCommit = { onConfigChange(config.copy(cardBorderAlphaPct = it)) },
                )
            }

            // 7. 等宽数字
            MaaSettingSwitchRow(
                title = stringResource(R.string.custom_theme_tabular_numbers_title),
                description = stringResource(R.string.custom_theme_tabular_numbers_desc),
                checked = config.tabularNumbers,
                onCheckedChange = { onConfigChange(config.copy(tabularNumbers = it)) },
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ColorSwatchEditorRow(
    label: String,
    currentHex: String,
    swatches: List<String>,
    onHexSelected: (String) -> Unit,
) {
    var hexInput by remember(currentHex) { mutableStateOf(currentHex) }
    LaunchedEffect(currentHex) {
        if (CustomThemeConfig.normalizeHex(hexInput) != currentHex) {
            hexInput = currentHex
        }
    }
    val previewColor = CustomThemeConfig.parseColorOrDefault(currentHex, MaterialTheme.colorScheme.primary)

    Column(
        modifier = Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.bodyMedium,
                fontWeight = FontWeight.Medium,
            )
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Box(
                    modifier = Modifier
                        .size(14.dp)
                        .clip(CircleShape)
                        .background(previewColor)
                        .border(1.dp, MaterialTheme.colorScheme.outline.copy(alpha = 0.6f), CircleShape),
                )
                Text(
                    text = currentHex,
                    style = MaterialTheme.typography.labelMedium,
                    fontFamily = FontFamily.Monospace,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        FlowRow(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            swatches.forEach { swatchHex ->
                val color = CustomThemeConfig.parseColorOrDefault(swatchHex, Color.Gray)
                val selected = currentHex.equals(swatchHex, ignoreCase = true)
                val checkTint = if (color.luminance() > 0.45f) Color(0xFF141318) else Color.White
                Box(
                    modifier = Modifier
                        .size(30.dp)
                        .clip(CircleShape)
                        .background(color)
                        .border(
                            width = if (selected) 2.dp else 1.dp,
                            color = if (selected) {
                                MaterialTheme.colorScheme.primary
                            } else {
                                MaterialTheme.colorScheme.outline.copy(alpha = 0.5f)
                            },
                            shape = CircleShape,
                        )
                        .clickable { onHexSelected(swatchHex) },
                    contentAlignment = Alignment.Center,
                ) {
                    if (selected) {
                        Icon(
                            imageVector = Icons.Outlined.Check,
                            contentDescription = null,
                            tint = checkTint,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                }
            }
        }

        OutlinedTextField(
            value = hexInput,
            onValueChange = { raw ->
                val filtered = raw.filter { it == '#' || it in '0'..'9' || it in 'a'..'f' || it in 'A'..'F' }.take(7)
                hexInput = filtered
                CustomThemeConfig.normalizeHex(filtered)?.let { validHex ->
                    if (!validHex.equals(currentHex, ignoreCase = true)) {
                        onHexSelected(validHex)
                    }
                }
            },
            singleLine = true,
            label = { Text(text = stringResource(R.string.custom_theme_hex_hint)) },
            modifier = Modifier.fillMaxWidth(),
            textStyle = MaterialTheme.typography.bodySmall.copy(fontFamily = FontFamily.Monospace),
        )
    }
}
