package com.aliothmoon.maafw.ui.crop

import android.widget.Toast
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.DeleteOutline
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.Info
import androidx.compose.material.icons.outlined.NotificationsActive
import androidx.compose.material.icons.outlined.NotificationsOff
import androidx.compose.material.icons.outlined.Schedule
import androidx.compose.material.icons.outlined.WarningAmber
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import kotlinx.coroutines.flow.StateFlow
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.compost.AndroidCompostReminderNotifier
import com.aliothmoon.maafw.compost.CompostReminderGateway
import com.aliothmoon.maafw.compost.CompostSlotRecord
import com.aliothmoon.maafw.compost.CompostSlotStatus
import com.aliothmoon.maafw.compost.CompostTimerSpec
import com.aliothmoon.maafw.compost.CompostTimerStore
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.crop.CropCatalog
import com.aliothmoon.maafw.crop.CropMarketCalculator
import com.aliothmoon.maafw.crop.CropMarketPlanResult
import com.aliothmoon.maafw.crop.CropMarketSession
import com.aliothmoon.maafw.crop.MarketAdviceKind
import com.aliothmoon.maafw.crop.MarketAdviceTone
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.OpaqueTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSwitchRow
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.components.MaaValueSlider
import com.aliothmoon.maafw.ui.compost.CompostTimerViewModel
import com.aliothmoon.maafw.ui.compost.FertilizerPlannerHost
import com.aliothmoon.maafw.ui.compost.formatCountdown
import java.io.File
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.TimeZone
import kotlin.math.roundToInt
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

private enum class CropFertilizerSubTab {
    PLANNER,
    TIMERS,
}

private val CROP_COMPOST_DUE_FORMATTER: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm")

/**
 * Tab 4：今日菜市行情计算器（12:00/20:00 刷价实时倒计时、自家/友邻溢价滑块、每日 200 上限单/多作物利润最大化分配与非当期 5 折亏损警告）。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun CropMarketTab(
    state: CropWorkbenchUiState,
    marketNowMsFlow: StateFlow<Long>,
    languageTag: String,
    onSetUseLocalTz: (Boolean) -> Unit,
    onSelectCrop: (Int) -> Unit,
    onQuantityChange: (Int) -> Unit,
    onDailyUsedChange: (Int) -> Unit,
    onOwnPriceChange: (Int) -> Unit,
    onFriendPriceChange: (Int) -> Unit,
    onCurrentPeriodChange: (Boolean) -> Unit,
    onUseKingUnitChange: (Boolean) -> Unit,
    onAddToBasket: () -> Unit,
    onRemoveBasketOffer: (Int) -> Unit,
    onClearBasket: () -> Unit,
) {
    val context = LocalContext.current
    val pagePad = MaaTheme.style.layout.pageHorizontalPadding
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val plan = state.marketPlan
    val batchPlan = state.marketBatchPlan
    val marketNowMs by marketNowMsFlow.collectAsStateWithLifecycle()

    val utcOffsetHours = remember(state.marketUseLocalTz, marketNowMs) {
        if (state.marketUseLocalTz) {
            TimeZone.getDefault().getOffset(marketNowMs) / 3_600_000
        } else {
            CropMarketCalculator.DEFAULT_CN_UTC_OFFSET_HOURS
        }
    }
    val marketWindow = remember(marketNowMs, utcOffsetHours) {
        CropMarketCalculator.evaluateMarketWindow(marketNowMs, utcOffsetHours)
    }
    val countdownText = remember(marketWindow.remainingMs) {
        CropMarketCalculator.formatCountdownHms(marketWindow.remainingMs)
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = pagePad,
            end = pagePad,
            top = MaaDesignTokens.Spacing.sm,
            bottom = 28.dp,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        // 1. 12:00 / 20:00 刷价实时倒计时卡
        item(key = "market_window") {
            MaaCard {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Schedule,
                            contentDescription = null,
                            tint = scheme.primary,
                            modifier = Modifier.size(18.dp),
                        )
                        Text(
                            text = stringResource(
                                if (marketWindow.session == CropMarketSession.NOON) {
                                    R.string.crop_hb_market_window_noon
                                } else {
                                    R.string.crop_hb_market_window_evening
                                },
                            ),
                            style = MaterialTheme.typography.titleSmall,
                            fontWeight = FontWeight.Bold,
                        )
                    }
                    MaaToneBadge(
                        text = stringResource(
                            R.string.crop_hb_market_next_reset_fmt,
                            marketWindow.nextResetHour,
                            countdownText,
                        ),
                        tone = palette.info,
                    )
                }

                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.crop_hb_market_tz_cn),
                        selected = !state.marketUseLocalTz,
                        onClick = { onSetUseLocalTz(false) },
                    )
                    MaaChoiceChip(
                        label = stringResource(R.string.crop_hb_market_tz_local),
                        selected = state.marketUseLocalTz,
                        onClick = { onSetUseLocalTz(true) },
                    )
                }

                Text(
                    text = stringResource(
                        R.string.crop_hb_market_limits_fmt,
                        CropMarketCalculator.DAILY_TOTAL_LIMIT,
                        CropMarketCalculator.OWN_PER_CROP_LIMIT,
                        CropMarketCalculator.FRIEND_PER_CROP_LIMIT,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        }

        // 2. 参数输入卡（14 作物选择 + 库存/已售 + 本星/友邻溢价滑块 + 当期/果王开关）
        item(key = "market_inputs") {
            MaaCard(title = stringResource(R.string.crop_hb_market_select_crop)) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    CropCatalog.MARKET_CROPS.forEach { crop ->
                        MaaChoiceChip(
                            label = crop.localizedName(languageTag),
                            selected = crop.seedId == state.marketCrop.seedId,
                            onClick = { onSelectCrop(crop.seedId) },
                        )
                    }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    OutlinedTextField(
                        value = state.marketQuantity.toString(),
                        onValueChange = { raw ->
                            val parsed = raw.filter { it.isDigit() }.take(3).toIntOrNull() ?: 0
                            onQuantityChange(parsed)
                        },
                        label = { Text(stringResource(R.string.crop_hb_market_qty_label)) },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier.weight(1f),
                    )
                    OutlinedTextField(
                        value = state.marketDailyUsed.toString(),
                        onValueChange = { raw ->
                            val parsed = raw.filter { it.isDigit() }.take(3).toIntOrNull() ?: 0
                            onDailyUsedChange(parsed)
                        },
                        label = { Text(stringResource(R.string.crop_hb_market_daily_used_label)) },
                        singleLine = true,
                        keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                        modifier = Modifier.weight(1f),
                    )
                }

                val periodFactor = if (state.marketIsCurrentPeriod) {
                    1.0
                } else {
                    CropMarketCalculator.NON_CURRENT_PERIOD_DISCOUNT_PCT / 100.0
                }
                MaaValueSlider(
                    label = stringResource(R.string.crop_hb_market_own_price_label),
                    value = state.marketOwnPricePct,
                    range = CropMarketCalculator.MIN_PRICE_PCT..CropMarketCalculator.MAX_PRICE_PCT,
                    onValueCommit = onOwnPriceChange,
                    onDrag = onOwnPriceChange,
                    valueText = { rawPct ->
                        val snapped = ((rawPct + 2) / 5) * 5
                        val unit = (plan.unitBasePrice * (snapped / 100.0) * periodFactor).roundToInt()
                        context.getString(R.string.crop_hb_market_slider_val_fmt, snapped, unit)
                    },
                )

                MaaValueSlider(
                    label = stringResource(R.string.crop_hb_market_friend_price_label),
                    value = state.marketFriendPricePct,
                    range = CropMarketCalculator.MIN_PRICE_PCT..CropMarketCalculator.MAX_PRICE_PCT,
                    onValueCommit = onFriendPriceChange,
                    onDrag = onFriendPriceChange,
                    valueText = { rawPct ->
                        val snapped = ((rawPct + 2) / 5) * 5
                        val unit = (plan.unitBasePrice * (snapped / 100.0) * periodFactor).roundToInt()
                        context.getString(R.string.crop_hb_market_slider_val_fmt, snapped, unit)
                    },
                )

                HorizontalDivider()

                MaaSwitchRow(
                    label = stringResource(R.string.crop_hb_market_current_period),
                    checked = state.marketIsCurrentPeriod,
                    onCheckedChange = onCurrentPeriodChange,
                )
                MaaSwitchRow(
                    label = stringResource(R.string.crop_hb_market_king_unit),
                    checked = state.marketUseKingUnit,
                    onCheckedChange = onUseKingUnitChange,
                )
            }
        }

        // 3. 策略建议与收益分配卡片
        item(key = "market_results") {
            val adviceTone = when (plan.adviceTone) {
                MarketAdviceTone.SUCCESS -> palette.success
                MarketAdviceTone.WARNING -> palette.warning
                MarketAdviceTone.INFO -> palette.info
            }
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Surface(
                    modifier = Modifier.fillMaxWidth(),
                    shape = RoundedCornerShape(12.dp),
                    color = adviceTone.container.copy(alpha = 0.72f),
                    border = BorderStroke(1.dp, adviceTone.content.copy(alpha = 0.45f)),
                ) {
                    Row(
                        modifier = Modifier.padding(12.dp),
                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                        verticalAlignment = Alignment.Top,
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.Info,
                            contentDescription = null,
                            tint = adviceTone.content,
                            modifier = Modifier.size(18.dp),
                        )
                        Text(
                            text = marketAdviceText(plan),
                            style = MaterialTheme.typography.bodySmall,
                            fontWeight = FontWeight.Medium,
                            color = scheme.onSurface,
                        )
                    }
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    MarketKpiCard(
                        label = stringResource(R.string.crop_hb_market_total_revenue),
                        value = stringResource(R.string.crop_hb_coins_fmt, plan.totalRevenue),
                        highlight = true,
                        modifier = Modifier.weight(1f),
                    )
                    MarketKpiCard(
                        label = stringResource(R.string.crop_hb_market_friend_gain),
                        value = "+${plan.friendExtraGain}",
                        highlight = plan.friendExtraGain > 0,
                        modifier = Modifier.weight(1f),
                    )
                }

                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    MarketKpiCard(
                        label = stringResource(R.string.crop_hb_market_dispatch_split),
                        value = stringResource(
                            R.string.crop_hb_market_dispatch_split_fmt,
                            plan.sellOwnCount,
                            plan.sellFriendCount,
                        ),
                        highlight = false,
                        modifier = Modifier.weight(1f),
                    )
                    MarketKpiCard(
                        label = stringResource(R.string.crop_hb_market_remaining_stock),
                        value = plan.remainingCount.toString(),
                        highlight = false,
                        modifier = Modifier.weight(1f),
                    )
                }

                if (plan.nonCurrentLoss > 0) {
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(12.dp),
                        color = scheme.errorContainer,
                        border = BorderStroke(1.dp, scheme.error.copy(alpha = 0.5f)),
                    ) {
                        Row(
                            modifier = Modifier.padding(12.dp),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                            verticalAlignment = Alignment.Top,
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.WarningAmber,
                                contentDescription = null,
                                tint = scheme.onErrorContainer,
                                modifier = Modifier.size(18.dp),
                            )
                            Text(
                                text = stringResource(R.string.crop_hb_market_non_current_warn_fmt, plan.nonCurrentLoss),
                                style = MaterialTheme.typography.bodySmall,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onErrorContainer,
                            )
                        }
                    }
                }
            }
        }

        // 4. 多作物 200 额度利润最大化清单
        item(key = "market_batch_optimizer") {
            MaaCard(
                title = stringResource(R.string.crop_hb_market_batch_title),
                trailing = {
                    Row(horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                        TextButton(onClick = onAddToBasket) {
                            Text(text = stringResource(R.string.crop_hb_market_batch_add))
                        }
                        if (state.marketBasketOffers.isNotEmpty()) {
                            TextButton(onClick = onClearBasket) {
                                Text(text = stringResource(R.string.crop_hb_market_batch_clear))
                            }
                        }
                    }
                },
            ) {
                if (batchPlan.lines.isEmpty()) {
                    Text(
                        text = stringResource(R.string.crop_hb_market_batch_hint),
                        style = MaterialTheme.typography.bodySmall,
                        color = scheme.onSurfaceVariant,
                    )
                } else {
                    Text(
                        text = stringResource(
                            R.string.crop_hb_market_batch_summary_fmt,
                            batchPlan.totalSoldCount,
                            batchPlan.remainingDailyQuota,
                            batchPlan.totalRevenue,
                        ),
                        style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.primary,
                    )
                    if (batchPlan.totalNonCurrentLoss > 0) {
                        Text(
                            text = stringResource(
                                R.string.crop_hb_market_non_current_warn_fmt,
                                batchPlan.totalNonCurrentLoss,
                            ),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.error,
                        )
                    }
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        batchPlan.lines.forEach { line ->
                            Surface(
                                modifier = Modifier.fillMaxWidth(),
                                shape = RoundedCornerShape(10.dp),
                                color = scheme.surfaceVariant.copy(alpha = 0.4f),
                            ) {
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 10.dp, vertical = 8.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    Column(
                                        modifier = Modifier.weight(1f),
                                        verticalArrangement = Arrangement.spacedBy(2.dp),
                                    ) {
                                        Text(
                                            text = line.crop.localizedName(languageTag),
                                            style = MaterialTheme.typography.labelLarge,
                                            fontWeight = FontWeight.SemiBold,
                                        )
                                        Text(
                                            text = stringResource(
                                                R.string.crop_hb_market_batch_line_fmt,
                                                line.sellOwnCount,
                                                line.ownUnitPrice,
                                                line.sellFriendCount,
                                                line.friendUnitPrice,
                                                line.remainingCount,
                                                line.revenue,
                                            ),
                                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                                            color = scheme.onSurfaceVariant,
                                        )
                                    }
                                    IconButton(
                                        onClick = { onRemoveBasketOffer(line.crop.seedId) },
                                        modifier = Modifier.size(28.dp),
                                    ) {
                                        Icon(
                                            imageVector = Icons.Outlined.Close,
                                            contentDescription = stringResource(R.string.crop_hb_market_batch_remove),
                                            modifier = Modifier.size(16.dp),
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
}

@Composable
private fun marketAdviceText(plan: CropMarketPlanResult): String = when (plan.adviceKind) {
    MarketAdviceKind.EMPTY -> stringResource(R.string.crop_hb_market_advice_empty)
    MarketAdviceKind.DAILY_LIMIT_REACHED -> stringResource(R.string.crop_hb_market_advice_limit)
    MarketAdviceKind.OFF_PERIOD -> stringResource(R.string.crop_hb_market_advice_off_period)
    MarketAdviceKind.HIGH_FRIEND -> stringResource(
        R.string.crop_hb_market_advice_high_friend_fmt,
        plan.friendPricePct,
        plan.sellFriendCount,
        plan.friendExtraGain,
    )
    MarketAdviceKind.HIGH_OWN -> stringResource(
        R.string.crop_hb_market_advice_high_own_fmt,
        plan.ownPricePct,
        plan.sellOwnCount,
    )
    MarketAdviceKind.MID -> stringResource(R.string.crop_hb_market_advice_mid)
    MarketAdviceKind.LOW -> stringResource(R.string.crop_hb_market_advice_low)
}

@Composable
private fun MarketKpiCard(
    label: String,
    value: String,
    highlight: Boolean,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        modifier = modifier,
        shape = RoundedCornerShape(MaaTheme.style.radii.card),
        color = if (highlight) scheme.primaryContainer.copy(alpha = 0.4f) else scheme.surface,
        border = BorderStroke(1.dp, if (highlight) scheme.primary.copy(alpha = 0.45f) else scheme.outlineVariant),
    ) {
        Column(
            modifier = Modifier.padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
            )
            Text(
                text = value,
                style = MaterialTheme.typography.titleMedium.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.Bold,
                color = if (highlight) scheme.primary else scheme.onSurface,
            )
        }
    }
}

/**
 * Tab 5：配肥中心页签。
 * 直接复用既有 `FertilizerPlannerHost`（`FertilizerDeadlineWizardCard.kt`）以及 `CompostTimerStore` + `CompostTimerViewModel`，
 * 共享 `<AppPaths>/compost_timers/compost_timers.json` 持久化与系统提醒，不修改 `CompostTimerScreen.kt` 原文件。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun CropFertilizerTab(
    plantingLevel: Int,
    compostStore: CompostTimerStore?,
    compostNotifier: CompostReminderGateway?,
) {
    val context = LocalContext.current
    val resolvedStore = remember(compostStore, context) {
        compostStore ?: run {
            val baseDir = AppPaths.storageLayoutOrNull()?.externalRoot
                ?: context.getExternalFilesDir(null)
                ?: context.filesDir
            CompostTimerStore(
                storageDir = File(baseDir, CompostTimerStore.DIR_NAME),
                deferInitialLoad = true,
            )
        }
    }
    val resolvedNotifier = remember(compostNotifier, context) {
        compostNotifier ?: AndroidCompostReminderNotifier(context)
    }
    val compostVm: CompostTimerViewModel = viewModel(
        key = "crop_workbench_compost_vm",
        factory = remember(resolvedStore, resolvedNotifier) {
            object : ViewModelProvider.Factory {
                @Suppress("UNCHECKED_CAST")
                override fun <T : ViewModel> create(modelClass: Class<T>): T =
                    CompostTimerViewModel(
                        store = resolvedStore,
                        notifier = resolvedNotifier,
                    ) as T
            }
        },
    )
    LaunchedEffect(resolvedStore, compostVm) {
        if (!resolvedStore.isLoaded) {
            withContext(Dispatchers.IO) {
                resolvedStore.ensureLoaded()
            }
            compostVm.checkDueSlots()
        }
    }

    val compostState by compostVm.uiState.collectAsStateWithLifecycle()
    var subTab by rememberSaveable { mutableStateOf(CropFertilizerSubTab.PLANNER) }
    var showCreateDialog by rememberSaveable { mutableStateOf(false) }
    var pendingCancelSlot by remember { mutableStateOf<CompostSlotRecord?>(null) }
    var showUnblockDialog by remember { mutableStateOf(false) }

    val pagePad = MaaTheme.style.layout.pageHorizontalPadding
    val levelDef = CropCatalog.plantingLevel(plantingLevel)
    val palette = MaaTheme.palette

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = pagePad,
            end = pagePad,
            top = MaaDesignTokens.Spacing.sm,
            bottom = 28.dp,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        item(key = "fert_header") {
            Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                Text(
                    text = stringResource(
                        R.string.crop_hb_fert_level_banner_fmt,
                        levelDef.level,
                        levelDef.maxFertilizerBags,
                    ),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    MaaChoiceChip(
                        label = stringResource(R.string.compost_tab_planner),
                        selected = subTab == CropFertilizerSubTab.PLANNER,
                        onClick = { subTab = CropFertilizerSubTab.PLANNER },
                    )
                    MaaChoiceChip(
                        label = "${stringResource(R.string.compost_tab_timers)} (${compostState.activeSlots.size})",
                        selected = subTab == CropFertilizerSubTab.TIMERS,
                        onClick = { subTab = CropFertilizerSubTab.TIMERS },
                    )
                    if (subTab == CropFertilizerSubTab.TIMERS) {
                        MaaOutlinedButton(
                            onClick = { showCreateDialog = true },
                            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 6.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Add,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                            Spacer(Modifier.size(4.dp))
                            Text(text = stringResource(R.string.compost_action_add_batch))
                        }
                    }
                }
            }
        }

        if (subTab == CropFertilizerSubTab.PLANNER) {
            item(key = "embedded_fertilizer_planner") {
                FertilizerPlannerHost(
                    nowMs = compostState.nowMs,
                    onStartTimer = { bags, label ->
                        val slotIndex = compostState.recommendedSlotIndex()
                        if (compostVm.startBatch(slotIndex = slotIndex, bags = bags, label = label)) {
                            Toast.makeText(
                                context,
                                context.getString(R.string.compost_toast_timer_started_fmt, slotIndex, bags),
                                Toast.LENGTH_SHORT,
                            ).show()
                            subTab = CropFertilizerSubTab.TIMERS
                        } else {
                            Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                        }
                    },
                )
            }
        } else {
            if (compostState.isPersistBlocked || compostState.storageError != null) {
                item(key = "compost_storage_warn") {
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(MaaTheme.style.radii.card),
                        color = palette.warning.container.copy(alpha = 0.72f),
                        border = BorderStroke(1.dp, palette.warning.content.copy(alpha = 0.5f)),
                    ) {
                        Column(
                            modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                        ) {
                            Text(
                                text = stringResource(
                                    if (compostState.isPersistBlocked) R.string.compost_storage_blocked_title
                                    else R.string.compost_storage_recovered_title,
                                ),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                                color = palette.warning.content,
                            )
                            Text(
                                text = stringResource(
                                    if (compostState.isPersistBlocked) R.string.compost_storage_blocked_hint
                                    else R.string.compost_storage_recovered_hint,
                                ),
                                style = MaterialTheme.typography.bodySmall,
                            )
                            if (compostState.isPersistBlocked) {
                                MaaOutlinedButton(onClick = { showUnblockDialog = true }) {
                                    Text(text = stringResource(R.string.compost_storage_reset_confirm))
                                }
                            }
                        }
                    }
                }
            }

            item(key = "compost_overview") {
                MaaCard(title = stringResource(R.string.compost_overview_title)) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceEvenly,
                    ) {
                        EmbeddedCompostMetric(
                            label = stringResource(R.string.compost_metric_running),
                            value = compostState.runningCount.toString(),
                        )
                        EmbeddedCompostMetric(
                            label = stringResource(R.string.compost_metric_ready),
                            value = compostState.readyCount.toString(),
                        )
                        EmbeddedCompostMetric(
                            label = stringResource(R.string.compost_metric_capacity),
                            value = "${compostState.runningCount + compostState.readyCount}/${CompostTimerSpec.MAX_SLOT_INDEX}",
                        )
                    }
                    MaaSwitchRow(
                        label = stringResource(R.string.compost_reminder_switch_label),
                        checked = !compostState.reminderMuted,
                        onCheckedChange = { enabled ->
                            if (!compostVm.setReminderMuted(!enabled)) {
                                Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                            }
                        },
                    )
                    if (compostState.readyCount > 0) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            MaaToneBadge(
                                text = stringResource(R.string.compost_ready_banner_fmt, compostState.readyCount),
                                tone = palette.success,
                            )
                            TextButton(
                                onClick = {
                                    val removed = compostVm.clearAllReady()
                                    if (removed > 0) {
                                        Toast.makeText(
                                            context,
                                            context.getString(R.string.compost_toast_cleared_ready_fmt, removed),
                                            Toast.LENGTH_SHORT,
                                        ).show()
                                    }
                                },
                            ) {
                                Text(text = stringResource(R.string.compost_action_clear_all_ready))
                            }
                        }
                    }
                }
            }

            if (compostState.activeSlots.isEmpty()) {
                item(key = "compost_empty") {
                    MaaCard {
                        MaaEmptyState(
                            icon = Icons.Outlined.Eco,
                            title = stringResource(R.string.compost_empty_title),
                            hint = stringResource(R.string.compost_empty_hint),
                            modifier = Modifier.padding(vertical = MaaDesignTokens.Spacing.lg),
                            action = {
                                MaaButton(onClick = { showCreateDialog = true }) {
                                    Text(text = stringResource(R.string.compost_action_add_batch))
                                }
                            },
                        )
                    }
                }
            } else {
                items(items = compostState.activeSlots, key = { it.id }) { slot ->
                    EmbeddedCompostSlotCard(
                        slot = slot,
                        nowMs = compostState.nowMs,
                        globalMuted = compostState.reminderMuted,
                        onToggleReminder = { enabled ->
                            if (!compostVm.setSlotReminderEnabled(slot.id, enabled)) {
                                Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                            }
                        },
                        onPrimaryAction = {
                            if (slot.statusAt(compostState.nowMs) == CompostSlotStatus.READY) {
                                compostVm.clearSlot(slot.id)
                            } else {
                                pendingCancelSlot = slot
                            }
                        },
                    )
                }
            }
        }
    }

    if (showCreateDialog) {
        EmbeddedCompostStartDialog(
            initialSlotIndex = compostState.recommendedSlotIndex(),
            occupiedSlotIndices = compostState.activeSlots.mapTo(HashSet()) { it.slotIndex },
            defaultBags = levelDef.maxFertilizerBags.coerceIn(10, 75),
            onDismiss = { showCreateDialog = false },
            onConfirm = { slotIndex, bags, label, customMinutes ->
                val ok = compostVm.startBatch(
                    slotIndex = slotIndex,
                    bags = bags,
                    label = label,
                    customDurationMinutes = customMinutes,
                )
                if (ok) {
                    showCreateDialog = false
                } else {
                    Toast.makeText(context, R.string.compost_toast_save_failed, Toast.LENGTH_SHORT).show()
                }
            },
        )
    }

    pendingCancelSlot?.let { target ->
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { pendingCancelSlot = null },
                title = { Text(text = stringResource(R.string.compost_cancel_confirm_title)) },
                text = {
                    val slotName = target.label.ifBlank {
                        stringResource(R.string.compost_slot_default_name_fmt, target.slotIndex)
                    }
                    Text(text = stringResource(R.string.compost_cancel_confirm_body_fmt, slotName, target.bags))
                },
                confirmButton = {
                    TextButton(
                        onClick = {
                            compostVm.clearSlot(target.id)
                            pendingCancelSlot = null
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.compost_action_cancel_slot),
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                },
                dismissButton = {
                    TextButton(onClick = { pendingCancelSlot = null }) {
                        Text(text = stringResource(R.string.compost_action_keep_slot))
                    }
                },
            )
        }
    }

    if (showUnblockDialog) {
        OpaqueTheme {
            AlertDialog(
                onDismissRequest = { showUnblockDialog = false },
                title = { Text(text = stringResource(R.string.compost_storage_reset_title)) },
                text = { Text(text = stringResource(R.string.compost_storage_reset_body)) },
                confirmButton = {
                    TextButton(
                        onClick = {
                            compostVm.clearAndUnblockStorage()
                            showUnblockDialog = false
                        },
                    ) {
                        Text(
                            text = stringResource(R.string.compost_storage_reset_confirm),
                            color = MaterialTheme.colorScheme.error,
                        )
                    }
                },
                dismissButton = {
                    TextButton(onClick = { showUnblockDialog = false }) {
                        Text(text = stringResource(R.string.dialog_cancel))
                    }
                },
            )
        }
    }
}

@Composable
private fun EmbeddedCompostMetric(label: String, value: String) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        Text(
            text = value,
            style = MaterialTheme.typography.headlineSmall.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.Bold,
            color = MaterialTheme.colorScheme.onSurface,
        )
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun EmbeddedCompostSlotCard(
    slot: CompostSlotRecord,
    nowMs: Long,
    globalMuted: Boolean,
    onToggleReminder: (Boolean) -> Unit,
    onPrimaryAction: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val status = slot.statusAt(nowMs)
    val isReady = status == CompostSlotStatus.READY
    val slotTitle = slot.label.ifBlank {
        stringResource(R.string.compost_slot_default_name_fmt, slot.slotIndex)
    }
    val remainingSecs = slot.remainingSeconds(nowMs)
    val progress = slot.progressFraction(nowMs)
    val progressPct = slot.progressPercent(nowMs)
    val dueText = remember(slot.dueAtMs) {
        runCatching {
            Instant.ofEpochMilli(slot.dueAtMs).atZone(ZoneId.systemDefault()).format(CROP_COMPOST_DUE_FORMATTER)
        }.getOrDefault("--:--")
    }
    val durationHours = slot.durationMinutes / 60
    val durationMins = slot.durationMinutes % 60

    MaaCard(
        title = slotTitle,
        trailing = {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                MaaToneBadge(
                    text = stringResource(
                        if (isReady) R.string.compost_status_ready else R.string.compost_status_running,
                    ),
                    tone = if (isReady) palette.success else palette.info,
                )
                IconButton(
                    onClick = { onToggleReminder(!slot.reminderEnabled) },
                    enabled = !globalMuted,
                ) {
                    Icon(
                        imageVector = if (slot.reminderEnabled && !globalMuted) {
                            Icons.Outlined.NotificationsActive
                        } else {
                            Icons.Outlined.NotificationsOff
                        },
                        contentDescription = stringResource(R.string.compost_reminder_switch_label),
                        tint = if (slot.reminderEnabled && !globalMuted) {
                            scheme.primary
                        } else {
                            scheme.onSurfaceVariant
                        },
                        modifier = Modifier.size(18.dp),
                    )
                }
            }
        },
    ) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.Bottom,
        ) {
            Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                Text(
                    text = stringResource(
                        if (isReady) R.string.compost_label_ready_to_collect
                        else R.string.compost_label_remaining,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                Text(
                    text = if (isReady) {
                        stringResource(R.string.compost_status_ready)
                    } else {
                        formatCountdown(remainingSecs)
                    },
                    style = MaterialTheme.typography.headlineMedium.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Bold,
                    color = if (isReady) palette.success.content else scheme.primary,
                )
            }
            Column(horizontalAlignment = Alignment.End) {
                Text(
                    text = stringResource(R.string.compost_label_due_at_fmt, dueText),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    fontWeight = FontWeight.Medium,
                    color = scheme.onSurface,
                )
                Text(
                    text = stringResource(
                        R.string.compost_batch_meta_fmt,
                        slot.bags,
                        durationHours,
                        durationMins,
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
            }
        }

        if (!isReady) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                LinearProgressIndicator(
                    progress = { progress },
                    modifier = Modifier
                        .weight(1f)
                        .height(6.dp)
                        .clip(RoundedCornerShape(3.dp)),
                )
                Text(
                    text = "$progressPct%",
                    style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                    color = scheme.onSurfaceVariant,
                )
            }
        }

        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.End,
        ) {
            if (isReady) {
                MaaButton(onClick = onPrimaryAction) {
                    Icon(
                        imageVector = Icons.Outlined.CheckCircle,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.size(6.dp))
                    Text(text = stringResource(R.string.compost_action_collect_clear))
                }
            } else {
                MaaOutlinedButton(onClick = onPrimaryAction) {
                    Icon(
                        imageVector = Icons.Outlined.DeleteOutline,
                        contentDescription = null,
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.size(6.dp))
                    Text(text = stringResource(R.string.compost_action_cancel_slot))
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun EmbeddedCompostStartDialog(
    initialSlotIndex: Int,
    occupiedSlotIndices: Set<Int>,
    defaultBags: Int,
    onDismiss: () -> Unit,
    onConfirm: (slotIndex: Int, bags: Int, label: String, customMinutes: Int?) -> Unit,
) {
    var selectedSlot by remember { mutableIntStateOf(initialSlotIndex) }
    val initialTier = remember(defaultBags) {
        CompostTimerSpec.OFFICIAL_BAG_TIERS.lastOrNull { it <= defaultBags } ?: 50
    }
    var selectedBags by remember { mutableIntStateOf(initialTier) }
    var labelDraft by remember { mutableStateOf("") }
    var useCustomMinutes by remember { mutableStateOf(false) }
    var customMinutesDraft by remember { mutableStateOf("") }

    val standardMinutes = remember(selectedBags) { CompostTimerSpec.expectedDurationMinutes(selectedBags) }
    val parsedCustom = customMinutesDraft.trim().toIntOrNull()
    val effectiveCustom = if (useCustomMinutes) parsedCustom else null
    val validCustom = !useCustomMinutes || (
        effectiveCustom != null &&
            effectiveCustom in CompostTimerSpec.MIN_CUSTOM_MINUTES..CompostTimerSpec.MAX_CUSTOM_MINUTES
        )

    OpaqueTheme {
        AlertDialog(
            onDismissRequest = onDismiss,
            title = { Text(text = stringResource(R.string.compost_dialog_start_title)) },
            text = {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
                ) {
                    Text(
                        text = stringResource(R.string.compost_dialog_slot_label),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        for (idx in CompostTimerSpec.MIN_SLOT_INDEX..CompostTimerSpec.MAX_SLOT_INDEX) {
                            val busyMark = if (idx in occupiedSlotIndices) "*" else ""
                            MaaChoiceChip(
                                label = "#$idx$busyMark",
                                selected = selectedSlot == idx,
                                onClick = { selectedSlot = idx },
                            )
                        }
                    }

                    Text(
                        text = stringResource(R.string.compost_dialog_bags_label),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        CompostTimerSpec.OFFICIAL_BAG_TIERS.forEach { bags ->
                            MaaChoiceChip(
                                label = stringResource(R.string.compost_bags_chip_fmt, bags),
                                selected = selectedBags == bags,
                                onClick = { selectedBags = bags },
                            )
                        }
                    }

                    Text(
                        text = stringResource(
                            R.string.compost_dialog_standard_duration_fmt,
                            standardMinutes / 60,
                            standardMinutes % 60,
                        ),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )

                    MaaSwitchRow(
                        label = stringResource(R.string.compost_dialog_custom_duration_switch),
                        checked = useCustomMinutes,
                        onCheckedChange = { enabled ->
                            useCustomMinutes = enabled
                            if (enabled && customMinutesDraft.isBlank()) {
                                customMinutesDraft = standardMinutes.toString()
                            }
                        },
                    )

                    if (useCustomMinutes) {
                        OutlinedTextField(
                            value = customMinutesDraft,
                            onValueChange = { input ->
                                customMinutesDraft = input.filter { it.isDigit() }.take(4)
                            },
                            label = { Text(text = stringResource(R.string.compost_dialog_custom_minutes_label)) },
                            singleLine = true,
                            isError = !validCustom,
                            keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                            modifier = Modifier.fillMaxWidth(),
                        )
                    }

                    OutlinedTextField(
                        value = labelDraft,
                        onValueChange = { labelDraft = it.take(CompostTimerSpec.MAX_LABEL_LENGTH) },
                        label = { Text(text = stringResource(R.string.compost_dialog_note_label)) },
                        singleLine = true,
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            },
            confirmButton = {
                TextButton(
                    enabled = validCustom,
                    onClick = { onConfirm(selectedSlot, selectedBags, labelDraft, effectiveCustom) },
                ) {
                    Text(text = stringResource(R.string.compost_action_start))
                }
            },
            dismissButton = {
                TextButton(onClick = onDismiss) {
                    Text(text = stringResource(R.string.dialog_cancel))
                }
            },
        )
    }
}
