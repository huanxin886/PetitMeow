package com.aliothmoon.maafw.ui.settings

import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.CardGiftcard
import androidx.compose.material.icons.outlined.LocalFlorist
import androidx.compose.material.icons.outlined.RestaurantMenu
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.res.stringResource
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.redeem.RedeemCodeSyncBus
import com.aliothmoon.maafw.redeem.RedeemCodeSyncRepository
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.serverGameDayKey
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingSwitchRow
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken
import java.util.Locale

/**
 * 实用工具独立可折叠分区（默认展开）：
 * 收获统计与效率报表、启用多账号统计、杂交种花工作台、菜谱工作台、在线兑换码同步与记录（整页推入）。
 */
@Composable
internal fun UtilityToolsSection(
    settingsState: SettingsUiState,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onOpenFishingStats: () -> Unit,
    onOpenFlowerWorkbench: () -> Unit,
    onOpenRecipeWorkbench: () -> Unit = {},
    onOpenRedeemCodes: () -> Unit,
) {
    val fishingStats by FishingStatsBus.state.collectAsStateWithLifecycle()
    val redeemSnap by RedeemCodeSyncBus.state.collectAsStateWithLifecycle()

    val todayCatches = remember(fishingStats) {
        fishingStats.days[serverGameDayKey(System.currentTimeMillis())]?.catches ?: 0
    }
    val redeemActiveCount = remember(redeemSnap) { redeemSnap.activeCatalogEntries().size }
    val redeemEffectiveAccount = remember(redeemSnap, settingsState.redeemSelectedAccountHash) {
        RedeemCodeSyncRepository.resolveEffectiveAccountHash(
            settingsState.redeemSelectedAccountHash,
            redeemSnap,
        )
    }
    val redeemDoneCount = remember(redeemSnap, redeemEffectiveAccount) {
        redeemSnap.recordsFor(redeemEffectiveAccount).size
    }
    val redeemSourceText = redeemSourceLabel(redeemSnap.catalog.source)

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_tools),
        revealToken = sectionRevealToken(SettingsSections.TOOLS),
        initialExpanded = true,
    ) {
        SettingSearchTarget(SettingAnchors.FISHING_STATS) {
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
                    null
                },
                info = stringResource(R.string.fishing_stats_entry_desc),
                onClick = onOpenFishingStats,
            )
        }
        SettingSearchTarget(SettingAnchors.MULTI_ACCOUNT_STATS) {
            MaaSettingSwitchRow(
                title = stringResource(R.string.account_multi_toggle_title),
                icon = MaaIcons.Layers,
                info = stringResource(R.string.account_multi_toggle_desc),
                checked = settingsState.multiAccountStatsEnabled,
                onCheckedChange = { enabled ->
                    onSettingsIntent(SettingsIntent.SetMultiAccountStatsEnabled(enabled))
                },
            )
        }
        SettingSearchTarget(SettingAnchors.FLOWER_WORKBENCH) {
            MaaSettingNavRow(
                title = stringResource(R.string.flower_workbench_title),
                icon = Icons.Outlined.LocalFlorist,
                info = stringResource(R.string.flower_workbench_summary),
                onClick = onOpenFlowerWorkbench,
            )
        }
        SettingSearchTarget(SettingAnchors.RECIPE_WORKBENCH) {
            MaaSettingNavRow(
                title = stringResource(R.string.recipe_workbench_title),
                icon = Icons.Outlined.RestaurantMenu,
                info = stringResource(R.string.recipe_workbench_subtitle),
                onClick = onOpenRecipeWorkbench,
            )
        }
        SettingSearchTarget(SettingAnchors.REDEEM_CODES) {
            MaaSettingNavRow(
                title = stringResource(R.string.redeem_sync_entry_title),
                icon = Icons.Outlined.CardGiftcard,
                description = if (redeemSnap.catalog.codes.isNotEmpty()) {
                    stringResource(
                        R.string.redeem_sync_entry_summary_fmt,
                        redeemActiveCount,
                        redeemDoneCount,
                        redeemSourceText,
                    )
                } else {
                    null
                },
                info = stringResource(R.string.redeem_sync_entry_desc),
                onClick = onOpenRedeemCodes,
            )
        }
    }
}
