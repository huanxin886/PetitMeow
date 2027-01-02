package com.aliothmoon.maafw.ui.settings

import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.MenuBook
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.diagnostics.HelpIndexRepository
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.components.openTrustedOfficialDocUrl
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken
import com.aliothmoon.maafw.theme.MaaIcons

/**
 * 设置页顶部「使用文档&引导」精简入口区（淘汰旧 6 章 MaaMarkdown 散文墙）：
 * - 离线帮助中心（L3 7 大场景原生 Compose 折叠卡）
 * - 90 秒新手向导（L0 三步分流向导随时重跑）
 * - 官网图文文档（安全拼接 petitmeow.cn 受信任域名直达）
 */
@Composable
internal fun UserGuideSection(
    onOpenOfflineHelpCenter: () -> Unit,
    onStartQuickSetupWizard: () -> Unit,
) {
    val context = LocalContext.current
    val configuration = LocalConfiguration.current
    val isEnglish = remember(configuration) {
        AppLocales.currentProjectTag().equals("en", ignoreCase = true)
    }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_user_guide),
        revealToken = sectionRevealToken(SettingsSections.USER_GUIDE),
        initialExpanded = false,
    ) {
        SettingSearchTarget(SettingAnchors.USER_GUIDE) {
            MaaSettingNavRow(
                title = stringResource(R.string.user_guide_offline_center_title),
                icon = MaaIcons.Help,
                description = stringResource(R.string.user_guide_offline_center_desc),
                onClick = onOpenOfflineHelpCenter,
            )
        }
        MaaSettingNavRow(
            title = stringResource(R.string.user_guide_wizard_title),
            icon = Icons.Outlined.Explore,
            description = stringResource(R.string.user_guide_wizard_desc),
            onClick = onStartQuickSetupWizard,
        )
        MaaSettingNavRow(
            title = stringResource(R.string.user_guide_official_docs_title),
            icon = Icons.AutoMirrored.Outlined.MenuBook,
            description = stringResource(R.string.user_guide_official_docs_desc),
            external = true,
            onClick = {
                openTrustedOfficialDocUrl(
                    context = context,
                    url = HelpIndexRepository.buildOfficialDocUrl(
                        docSlug = "guide",
                        isEnglish = isEnglish,
                    ),
                )
            },
        )
    }
}
