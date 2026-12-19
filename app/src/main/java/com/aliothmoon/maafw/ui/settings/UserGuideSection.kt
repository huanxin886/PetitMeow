package com.aliothmoon.maafw.ui.settings

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.HelpOutline
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.PhonelinkSetup
import androidx.compose.material.icons.outlined.PlayCircleOutline
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaMarkdown
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken

private data class GuideChapter(
    @param:StringRes val titleRes: Int,
    @param:StringRes val descRes: Int,
    val icon: ImageVector,
    @param:StringRes val bodyRes: Int,
)

private val BuiltinGuideChapters = listOf(
    GuideChapter(
        titleRes = R.string.user_guide_ch1_title,
        descRes = R.string.user_guide_ch1_desc,
        icon = Icons.Outlined.PlayCircleOutline,
        bodyRes = R.string.user_guide_ch1_body,
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch2_title,
        descRes = R.string.user_guide_ch2_desc,
        icon = Icons.Outlined.PhonelinkSetup,
        bodyRes = R.string.user_guide_ch2_body,
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch3_title,
        descRes = R.string.user_guide_ch3_desc,
        icon = Icons.Outlined.AutoAwesome,
        bodyRes = R.string.user_guide_ch3_body,
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch4_title,
        descRes = R.string.user_guide_ch4_desc,
        icon = Icons.AutoMirrored.Outlined.ScreenShare,
        bodyRes = R.string.user_guide_ch4_body,
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch5_title,
        descRes = R.string.user_guide_ch5_desc,
        icon = Icons.Outlined.Tune,
        bodyRes = R.string.user_guide_ch5_body,
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch6_title,
        descRes = R.string.user_guide_ch6_desc,
        icon = Icons.AutoMirrored.Outlined.HelpOutline,
        bodyRes = R.string.user_guide_ch6_body,
    ),
)

/**
 * 设置页顶部默认折叠的「使用文档&引导」分区：
 * - 第一项为「新手引导（画框分步教学）」入口，点击后启动跨页面聚光灯引导；
 * - 下方 6 篇内置 Markdown 指南全部支持页内小卡片展开阅读，不使用底部弹窗。
 */
@Composable
internal fun UserGuideSection(
    onStartGuidedTour: () -> Unit,
) {
    var expandedChapterIndex by rememberSaveable { mutableIntStateOf(-1) }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_user_guide),
        revealToken = sectionRevealToken(SettingsSections.USER_GUIDE),
        initialExpanded = false,
    ) {
        SettingSearchTarget(SettingAnchors.USER_GUIDE) {
            MaaSettingNavRow(
                title = stringResource(R.string.setup_guide_button_title),
                icon = Icons.Outlined.Explore,
                description = stringResource(R.string.setup_guide_button_desc),
                onClick = onStartGuidedTour,
            )
        }
        BuiltinGuideChapters.forEachIndexed { index, chapter ->
            val isExpanded = expandedChapterIndex == index
            MaaExpandableSettingRow(
                title = stringResource(chapter.titleRes),
                description = stringResource(chapter.descRes),
                icon = chapter.icon,
                expanded = isExpanded,
                onExpandedChange = { open ->
                    expandedChapterIndex = if (open) index else -1
                },
            ) {
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(10.dp),
                    color = MaterialTheme.colorScheme.surfaceContainerLowest,
                    border = BorderStroke(
                        width = MaaDesignTokens.Separator.thickness,
                        color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.65f),
                    ),
                ) {
                    MaaMarkdown(
                        text = stringResource(chapter.bodyRes),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurface,
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(horizontal = 12.dp, vertical = 10.dp),
                    )
                }
            }
        }
    }
}
