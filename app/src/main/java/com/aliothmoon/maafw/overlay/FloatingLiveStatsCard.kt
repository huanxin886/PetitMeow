package com.aliothmoon.maafw.overlay

import android.app.Application
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.graphics.Color
import android.provider.Settings
import android.view.ViewGroup
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.ComposeView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.core.content.ContextCompat
import androidx.lifecycle.setViewTreeLifecycleOwner
import androidx.lifecycle.setViewTreeViewModelStoreOwner
import androidx.savedstate.setViewTreeSavedStateRegistryOwner
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.settings.AppSettingsGateway
import com.aliothmoon.maafw.stats.FishingLedgerSnapshot
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.stats.FishingStatsBus
import com.aliothmoon.maafw.stats.calcCatchRatePct
import com.aliothmoon.maafw.stats.calcEstimatedCatchesPerHour
import com.aliothmoon.maafw.theme.MaaFwTheme
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.ProvideUiScale
import com.aliothmoon.maafw.ui.tasks.formatLivePhaseLabel
import com.petterp.floatingx.FloatingX
import com.petterp.floatingx.assist.FxDisplayMode
import com.petterp.floatingx.assist.FxGravity
import com.petterp.floatingx.assist.FxScopeType
import com.petterp.floatingx.compose.enableComposeSupport
import java.util.Locale
import kotlin.math.roundToLong
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import timber.log.Timber

/** 悬浮实时统计卡展示模式（自动区分钓鱼与赶海任务）。 */
enum class LiveStatsCardMode {
    FISHING,
    SHORE,
}

/** 轻量悬浮统计胶囊的不可变展示快照。 */
data class LiveStatsCardSnapshot(
    val mode: LiveStatsCardMode = LiveStatsCardMode.FISHING,
    val isRunning: Boolean = false,
    val catches: Int = 0,
    val goldCount: Int = 0,
    val radiantCount: Int = 0,
    val casts: Int = 0,
    val catchesPerHour: Double = 0.0,
    val castHitRatePct: Double = 0.0,
    val elapsedSecs: Long = 0L,
    val phase: String? = null,
    val shellsPicked: Int = 0,
    val coralsPicked: Int = 0,
)

/**
 * 纯函数归约器：将 [LiveRunMetricsSnapshot]（可选叠加活跃 [FishingSessionRecord] 兜底）
 * 归约为实时钓鱼/赶海悬浮统计胶囊快照，供 UI 与 JVM 单元测试共享。
 */
fun reduceLiveStatsCardSnapshot(
    metrics: LiveRunMetricsSnapshot,
    nowMs: Long,
    activeFishingSession: FishingSessionRecord? = null,
): LiveStatsCardSnapshot {
    fun counterInt(key: String): Int =
        metrics.counters[key]
            ?.takeIf(Double::isFinite)
            ?.roundToLong()
            ?.toInt()
            ?.coerceAtLeast(0)
            ?: 0

    fun counterLong(key: String): Long =
        metrics.counters[key]
            ?.takeIf(Double::isFinite)
            ?.roundToLong()
            ?.coerceAtLeast(0L)
            ?: 0L

    val taskLower = metrics.activeTaskName.orEmpty().lowercase(Locale.ROOT)
    val tongsCaught = counterInt("tongs_caught")
    val shellsPicked = counterInt("shells_picked")
    val coralsPicked = counterInt("corals_picked")
    val rawCasts = maxOf(counterInt("casts"), metrics.fishingFunnel?.casts ?: 0)
    val isShoreMode = (
        "coastal_pickup" in taskLower ||
            "pickup" in taskLower ||
            "shore" in taskLower ||
            ((tongsCaught > 0 || shellsPicked > 0 || coralsPicked > 0) && rawCasts == 0)
        )

    val matchingSession = activeFishingSession?.takeIf { session ->
        !isShoreMode &&
            session.status == FishingSessionRecord.STATUS_RUNNING &&
            (metrics.runId == null || session.runId == null || session.runId == metrics.runId)
    }

    val isRunning = metrics.runId != null || matchingSession != null
    val reportedDuration = counterLong("duration_s")
    val wallElapsed = if (isRunning && metrics.startedAtMs > 0L && nowMs >= metrics.startedAtMs) {
        (nowMs - metrics.startedAtMs) / 1000L
    } else if (metrics.startedAtMs > 0L && metrics.updatedAtMs >= metrics.startedAtMs) {
        (metrics.updatedAtMs - metrics.startedAtMs) / 1000L
    } else {
        0L
    }
    val elapsedSecs = maxOf(reportedDuration, wallElapsed, matchingSession?.durationSecs ?: 0L)

    if (isShoreMode) {
        val totalShore = maxOf(counterInt("catches"), tongsCaught + shellsPicked + coralsPicked)
        val goldShore = maxOf(counterInt("gold_catches"), counterInt("gold_rarity_catches"))
        val radiantShore = counterInt("radiant_catches")
        val escapedShore = counterInt("escaped")
        val attempts = tongsCaught + escapedShore
        val hitRate = if (attempts > 0) calcCatchRatePct(tongsCaught, attempts) else 0.0
        return LiveStatsCardSnapshot(
            mode = LiveStatsCardMode.SHORE,
            isRunning = isRunning,
            catches = totalShore,
            goldCount = goldShore,
            radiantCount = radiantShore,
            casts = attempts,
            catchesPerHour = calcEstimatedCatchesPerHour(totalShore, elapsedSecs),
            castHitRatePct = hitRate,
            elapsedSecs = elapsedSecs,
            phase = metrics.phase,
            shellsPicked = shellsPicked,
            coralsPicked = coralsPicked,
        )
    }

    val catches = maxOf(
        counterInt("catches"),
        metrics.fishingFunnel?.catches ?: 0,
        matchingSession?.catches ?: 0,
    )
    val casts = maxOf(rawCasts, matchingSession?.casts ?: 0)
    val goldCount = maxOf(
        counterInt("gold_rarity_catches"),
        counterInt("gold_catches"),
        counterInt("gold_shadow_catches"),
        matchingSession?.goldRarityCatches ?: 0,
    )
    val radiantCount = maxOf(
        counterInt("radiant_catches"),
        matchingSession?.radiantCatches ?: 0,
    )

    return LiveStatsCardSnapshot(
        mode = LiveStatsCardMode.FISHING,
        isRunning = isRunning,
        catches = catches,
        goldCount = goldCount,
        radiantCount = radiantCount,
        casts = casts,
        catchesPerHour = calcEstimatedCatchesPerHour(catches, elapsedSecs),
        castHitRatePct = calcCatchRatePct(catches, casts),
        elapsedSecs = elapsedSecs,
        phase = metrics.phase,
    )
}

/** 格式化实时运行耗时（`MM:SS` 或 `H:MM:SS`）。 */
fun formatLiveStatsElapsed(elapsedSecs: Long): String {
    val safe = elapsedSecs.coerceAtLeast(0L)
    val hours = safe / 3600L
    val mins = (safe % 3600L) / 60L
    val secs = safe % 60L
    return if (hours > 0L) {
        String.format(Locale.US, "%d:%02d:%02d", hours, mins, secs)
    } else {
        String.format(Locale.US, "%02d:%02d", mins, secs)
    }
}

/**
 * 订阅 [LiveRunMetricsBus] 的轻量实时统计悬浮卡宿主：
 * 仅在 [active] 为 `true` 且任务运行中时按 2Hz 推进耗时显示，空闲或息屏时零额外唤醒。
 */
@Composable
fun FloatingLiveStatsCardHost(
    active: Boolean,
    collapsed: Boolean,
    onToggleCollapsed: () -> Unit,
    onClose: (() -> Unit)? = null,
    metricsFlow: StateFlow<LiveRunMetricsSnapshot> = LiveRunMetricsBus.state,
    fishingLedgerFlow: StateFlow<FishingLedgerSnapshot> = FishingStatsBus.state,
    modifier: Modifier = Modifier,
) {
    val metrics by metricsFlow.collectAsState()
    val fishingLedger by fishingLedgerFlow.collectAsState()
    var tickNowMs by remember { mutableLongStateOf(System.currentTimeMillis()) }

    val activeSession = remember(fishingLedger) {
        val activeId = fishingLedger.activeSessionId ?: return@remember null
        fishingLedger.allSessions.firstOrNull { it.sessionId == activeId }
    }
    val isLive = active && (metrics.runId != null || activeSession?.status == FishingSessionRecord.STATUS_RUNNING)

    LaunchedEffect(isLive) {
        tickNowMs = System.currentTimeMillis()
        while (isActive && isLive) {
            delay(LIVE_STATS_TICK_MS)
            tickNowMs = System.currentTimeMillis()
        }
    }

    val snapshot = remember(metrics, activeSession, tickNowMs) {
        reduceLiveStatsCardSnapshot(
            metrics = metrics,
            nowMs = tickNowMs,
            activeFishingSession = activeSession,
        )
    }

    FloatingLiveStatsCardContent(
        snapshot = snapshot,
        collapsed = collapsed,
        onToggleCollapsed = onToggleCollapsed,
        onClose = onClose,
        modifier = modifier,
    )
}

/**
 * 可独立复用与预览的轻量可折叠实时钓鱼/赶海统计悬浮卡 UI。
 */
@Composable
fun FloatingLiveStatsCardContent(
    snapshot: LiveStatsCardSnapshot,
    collapsed: Boolean,
    onToggleCollapsed: () -> Unit,
    onClose: (() -> Unit)? = null,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val rateText = String.format(Locale.US, "%.1f/h", snapshot.catchesPerHour)
    val hitText = String.format(Locale.US, "%.0f%%", snapshot.castHitRatePct)
    val elapsedText = formatLiveStatsElapsed(snapshot.elapsedSecs)

    if (collapsed) {
        // 折叠胶囊态：单行展示状态点、本次条数、金/焕彩与耗时，一键展开。
        Surface(
            onClick = onToggleCollapsed,
            shape = RoundedCornerShape(999.dp),
            color = scheme.surface.copy(alpha = 0.90f),
            border = BorderStroke(1.dp, scheme.outline.copy(alpha = 0.65f)),
            shadowElevation = 4.dp,
            modifier = modifier,
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                Box(
                    modifier = Modifier
                        .size(7.dp)
                        .clip(CircleShape)
                        .background(
                            if (snapshot.isRunning) palette.success.content else scheme.outline,
                        ),
                )
                Text(
                    text = "${snapshot.catches}",
                    style = MaterialTheme.typography.labelMedium.copy(
                        fontWeight = FontWeight.Bold,
                        fontFamily = FontFamily.Monospace,
                    ),
                    color = scheme.onSurface,
                )
                if (snapshot.goldCount > 0 || snapshot.radiantCount > 0) {
                    Text(
                        text = "${snapshot.goldCount}/${snapshot.radiantCount}",
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontWeight = FontWeight.SemiBold,
                            fontFamily = FontFamily.Monospace,
                        ),
                        color = palette.warning.content,
                    )
                }
                Text(
                    text = elapsedText,
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontFamily = FontFamily.Monospace,
                        fontSize = 10.sp,
                    ),
                    color = scheme.onSurfaceVariant,
                )
                Icon(
                    imageVector = Icons.Outlined.ExpandMore,
                    contentDescription = stringResource(R.string.stats_exp_live_expand_cd),
                    tint = scheme.onSurfaceVariant,
                    modifier = Modifier.size(16.dp),
                )
            }
        }
        return
    }

    // 展开态：紧凑半透明悬浮统计卡（本次条数 / 出金与焕彩 / 折算条/h / 抛竿命中率与耗时）。
    Surface(
        shape = RoundedCornerShape(14.dp),
        color = scheme.surface.copy(alpha = 0.92f),
        border = BorderStroke(1.dp, scheme.outline.copy(alpha = 0.65f)),
        shadowElevation = 6.dp,
        modifier = modifier.width(EXPANDED_CARD_WIDTH_DP.dp),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(5.dp),
                    modifier = Modifier.weight(1f),
                ) {
                    Box(
                        modifier = Modifier
                            .size(7.dp)
                            .clip(CircleShape)
                            .background(
                                if (snapshot.isRunning) palette.success.content else scheme.outline,
                            ),
                    )
                    Text(
                        text = stringResource(
                            if (snapshot.mode == LiveStatsCardMode.SHORE) {
                                R.string.stats_exp_live_title_shore
                            } else {
                                R.string.stats_exp_live_title_fishing
                            },
                        ),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                        color = scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                Row(verticalAlignment = Alignment.CenterVertically) {
                    IconButton(
                        onClick = onToggleCollapsed,
                        modifier = Modifier.size(22.dp),
                    ) {
                        Icon(
                            imageVector = Icons.Outlined.ExpandLess,
                            contentDescription = stringResource(R.string.stats_exp_live_collapse_cd),
                            tint = scheme.onSurfaceVariant,
                            modifier = Modifier.size(16.dp),
                        )
                    }
                    if (onClose != null) {
                        IconButton(
                            onClick = onClose,
                            modifier = Modifier.size(22.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Close,
                                contentDescription = stringResource(R.string.common_close),
                                tint = scheme.onSurfaceVariant,
                                modifier = Modifier.size(15.dp),
                            )
                        }
                    }
                }
            }

            HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                LiveStatsMetricCell(
                    label = stringResource(R.string.stats_exp_live_metric_catches),
                    value = snapshot.catches.toString(),
                    valueColor = scheme.primary,
                    modifier = Modifier.weight(1f),
                )
                LiveStatsMetricCell(
                    label = stringResource(R.string.stats_exp_live_metric_gold_radiant),
                    value = "${snapshot.goldCount} / ${snapshot.radiantCount}",
                    valueColor = palette.warning.content,
                    modifier = Modifier.weight(1f),
                )
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                LiveStatsMetricCell(
                    label = stringResource(R.string.stats_exp_live_metric_rate_per_hour),
                    value = rateText,
                    valueColor = palette.info.content,
                    modifier = Modifier.weight(1f),
                )
                LiveStatsMetricCell(
                    label = stringResource(
                        if (snapshot.mode == LiveStatsCardMode.SHORE) {
                            R.string.stats_exp_live_metric_shell_coral
                        } else {
                            R.string.stats_exp_live_metric_hit_rate
                        },
                    ),
                    value = if (snapshot.mode == LiveStatsCardMode.SHORE) {
                        "${snapshot.shellsPicked} / ${snapshot.coralsPicked}"
                    } else {
                        hitText
                    },
                    valueColor = palette.success.content,
                    modifier = Modifier.weight(1f),
                )
            }

            HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.45f))

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = formatLivePhaseLabel(snapshot.phase)
                        ?: stringResource(R.string.stats_exp_live_phase_idle),
                    style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f),
                )
                Text(
                    text = elapsedText,
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontFamily = FontFamily.Monospace,
                        fontWeight = FontWeight.SemiBold,
                        fontSize = 10.sp,
                    ),
                    color = scheme.onSurface,
                )
            }
        }
    }
}

@Composable
private fun LiveStatsMetricCell(
    label: String,
    value: String,
    valueColor: androidx.compose.ui.graphics.Color,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier = modifier,
        verticalArrangement = Arrangement.spacedBy(1.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
        Text(
            text = value,
            style = MaterialTheme.typography.titleSmall.copy(
                fontFamily = FontFamily.Monospace,
                fontWeight = FontWeight.Bold,
            ),
            color = valueColor,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

/**
 * 基于 FloatingX 的独立实时钓鱼/赶海统计悬浮卡控制器：
 * - 独立标签 [LIVE_STATS_CARD_TAG]，与 [FloatingMinimapController] 及 [OverlayController] 完全解耦；
 * - 默认沿用虚拟屏隔离守卫（仅 Shizuku/Root 且虚拟屏激活时允许显示，防止污染主屏截图），支持显式覆写；
 * - 监听息屏/解锁广播，息屏自动暂停计时刷新；[dismiss] 释放全部监听与 FloatingX 窗口。
 */
class FloatingLiveStatsCardController(
    private val context: Application,
    private val appSettings: AppSettingsGateway,
    private val metricsFlow: StateFlow<LiveRunMetricsSnapshot> = LiveRunMetricsBus.state,
    private val fishingLedgerFlow: StateFlow<FishingLedgerSnapshot> = FishingStatsBus.state,
) {
    private val viewModelOwner = OverlayViewModelOwner()

    private val _isShowing = MutableStateFlow(false)
    val isShowing: StateFlow<Boolean> = _isShowing.asStateFlow()

    private val _isCollapsed = MutableStateFlow(false)
    val isCollapsed: StateFlow<Boolean> = _isCollapsed.asStateFlow()

    private val _screenActive = MutableStateFlow(true)
    private var screenReceiver: BroadcastReceiver? = null

    fun show(
        backendMode: String,
        activeVirtualDisplayId: Int,
        allowPrimaryDisplay: Boolean = false,
    ): Boolean {
        if (!canShowLiveStatsCard(backendMode, activeVirtualDisplayId, allowPrimaryDisplay)) {
            Timber.w(
                "Refusing floating live stats card: backend=%s, virtualDisplayId=%d",
                backendMode,
                activeVirtualDisplayId,
            )
            dismiss()
            return false
        }
        if (!Settings.canDrawOverlays(context)) {
            Timber.w("Refusing floating live stats card: SYSTEM_ALERT_WINDOW not granted")
            dismiss()
            return false
        }
        ensureInstalled()
        registerScreenReceiver()
        viewModelOwner.start()
        _screenActive.value = true
        FloatingX.controlOrNull(LIVE_STATS_CARD_TAG)?.show()
        _isShowing.value = true
        return true
    }

    fun show(
        backend: RemoteBackend,
        activeVirtualDisplayId: Int,
        allowPrimaryDisplay: Boolean = false,
    ): Boolean = show(
        backendMode = PetitAgentEnv.backendModeValue(backend),
        activeVirtualDisplayId = activeVirtualDisplayId,
        allowPrimaryDisplay = allowPrimaryDisplay,
    )

    fun enforceIsolation(
        backendMode: String,
        activeVirtualDisplayId: Int,
        allowPrimaryDisplay: Boolean = false,
    ) {
        if (_isShowing.value && !canShowLiveStatsCard(backendMode, activeVirtualDisplayId, allowPrimaryDisplay)) {
            Timber.i("Dismissing floating live stats card due to isolation policy change")
            dismiss()
        }
    }

    fun toggleCollapsed() {
        setCollapsed(!_isCollapsed.value)
    }

    fun setCollapsed(collapsed: Boolean) {
        if (_isCollapsed.value == collapsed) return
        _isCollapsed.value = collapsed
        rebuildCardView()
    }

    fun dismiss() {
        unregisterScreenReceiver()
        runCatching { FloatingX.controlOrNull(LIVE_STATS_CARD_TAG)?.cancel() }
        viewModelOwner.stop()
        _isShowing.value = false
    }

    private fun ensureInstalled() {
        if (FloatingX.isInstalled(LIVE_STATS_CARD_TAG)) return
        FloatingX.install {
            enableComposeSupport()
            setContext(context)
            setTag(LIVE_STATS_CARD_TAG)
            setScopeType(FxScopeType.SYSTEM)
            setLayoutView(createCardView())
            setEnableEdgeAdsorption(true)
            setGravity(FxGravity.LEFT_OR_TOP)
            setEnableSafeArea(true)
            setEnableAnimation(false)
            setDisplayMode(FxDisplayMode.Normal)
        }
    }

    private fun rebuildCardView() {
        val control = FloatingX.controlOrNull(LIVE_STATS_CARD_TAG) ?: return
        val wasShowing = control.isShow()
        control.updateView(createCardView())
        if (wasShowing && !control.isShow()) {
            control.show()
        }
    }

    private fun createCardView(): ComposeView = ComposeView(context).apply {
        setBackgroundColor(Color.TRANSPARENT)
        layoutParams = ViewGroup.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        )
        setViewTreeLifecycleOwner(viewModelOwner)
        setViewTreeViewModelStoreOwner(viewModelOwner)
        setViewTreeSavedStateRegistryOwner(viewModelOwner)
        setContent {
            val themeStyle by appSettings.themeStyle.collectAsState()
            val uiScale by appSettings.uiScale.collectAsState()
            val showing by _isShowing.collectAsState()
            val collapsed by _isCollapsed.collectAsState()
            val screenOn by _screenActive.collectAsState()
            ProvideUiScale(uiScale, overlay = true) {
                MaaFwTheme(themeStyle = themeStyle) {
                    FloatingLiveStatsCardHost(
                        active = showing && screenOn,
                        collapsed = collapsed,
                        onToggleCollapsed = ::toggleCollapsed,
                        onClose = ::dismiss,
                        metricsFlow = metricsFlow,
                        fishingLedgerFlow = fishingLedgerFlow,
                    )
                }
            }
        }
    }

    private fun registerScreenReceiver() {
        if (screenReceiver != null) return
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(ctx: Context?, intent: Intent?) {
                when (intent?.action) {
                    Intent.ACTION_SCREEN_OFF -> _screenActive.value = false
                    Intent.ACTION_SCREEN_ON, Intent.ACTION_USER_PRESENT -> _screenActive.value = true
                }
            }
        }
        val filter = IntentFilter().apply {
            addAction(Intent.ACTION_SCREEN_OFF)
            addAction(Intent.ACTION_SCREEN_ON)
            addAction(Intent.ACTION_USER_PRESENT)
        }
        runCatching {
            ContextCompat.registerReceiver(
                context,
                receiver,
                filter,
                ContextCompat.RECEIVER_NOT_EXPORTED,
            )
            screenReceiver = receiver
        }.onFailure { err ->
            Timber.w(err, "Failed to register screen receiver for FloatingLiveStatsCardController")
        }
    }

    private fun unregisterScreenReceiver() {
        val receiver = screenReceiver ?: return
        screenReceiver = null
        runCatching { context.unregisterReceiver(receiver) }
    }

    companion object {
        const val LIVE_STATS_CARD_TAG = "maafw_floating_live_stats_card"

        /** 隔离守卫：默认复用虚拟屏物理隔离规则，避免悬浮卡遮挡前台截图。 */
        fun canShowLiveStatsCard(
            backendMode: String,
            activeVirtualDisplayId: Int,
            allowPrimaryDisplay: Boolean = false,
        ): Boolean = allowPrimaryDisplay ||
            FloatingMinimapController.canEnableFloatingMinimap(backendMode, activeVirtualDisplayId)
    }
}

private const val LIVE_STATS_TICK_MS = 500L
private const val EXPANDED_CARD_WIDTH_DP = 216
