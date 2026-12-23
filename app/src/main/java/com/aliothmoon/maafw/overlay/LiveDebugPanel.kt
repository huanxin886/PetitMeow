package com.aliothmoon.maafw.overlay

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.LiveRunMetricsBus
import com.aliothmoon.maafw.runner.LiveRunMetricsSnapshot
import com.aliothmoon.maafw.runner.RecentCastResult
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.tasks.formatLivePhaseLabel
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ORDER
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.isActive
import java.util.Locale

/** 悬浮窗主视图页签：小地图与实时调试（默认仅在开发者选项开启后露出切换入口）。 */
enum class FloatingOverlayTab {
    MINIMAP,
    LIVE_DEBUG,
}

/** 悬浮窗实时调试面板的只读展示快照（约 4Hz 限频更新）。 */
data class LiveDebugUiState(
    val phase: String? = null,
    val phaseElapsedMs: Long = 0L,
    val fpsCurrent: Double = 0.0,
    val fpsAvg: Double = 0.0,
    val hasFps: Boolean = false,
    val biteCc: Double? = null,
    val goldRatio: Double? = null,
    val recentCasts: List<RecentCastResult> = emptyList(),
    val roundIndex: Int? = null,
    val roundMs: Double? = null,
    val slowRound: Boolean = false,
    val isNativeNodeTimingFallback: Boolean = false,
    val roundTopOps: List<OpTimingEntry> = emptyList(),
    val hasMetrics: Boolean = false,
)

/**
 * 4Hz 限频门控器：两次刷新间隔小于 [minIntervalMs]（默认 250ms）时丢弃中间帧，
 * 避免高频 `@@PETIT:METRIC@@` 推动悬浮窗过度重组。
 */
class LiveDebugThrottler(
    private val minIntervalMs: Long = LIVE_DEBUG_REFRESH_INTERVAL_MS,
) {
    private val safeInterval = minIntervalMs.coerceAtLeast(1L)
    private var lastEmitMs: Long = Long.MIN_VALUE

    fun shouldEmit(nowMs: Long, force: Boolean = false): Boolean {
        if (force || lastEmitMs == Long.MIN_VALUE || nowMs - lastEmitMs >= safeInterval) {
            lastEmitMs = nowMs
            return true
        }
        return false
    }

    fun reset() {
        lastEmitMs = Long.MIN_VALUE
    }
}

const val LIVE_DEBUG_REFRESH_INTERVAL_MS = 250L
private const val LIVE_DEBUG_VISIBLE_CASTS = 5
private const val LIVE_DEBUG_VISIBLE_ROUND_OPS = 3

/** 将底层 [LiveRunMetricsSnapshot] 归约为实时调试面板展示状态。 */
fun buildLiveDebugUiState(
    snapshot: LiveRunMetricsSnapshot,
    nowMs: Long,
    maxRecentCasts: Int = LIVE_DEBUG_VISIBLE_CASTS,
): LiveDebugUiState {
    val anchor = when {
        snapshot.phaseStartedAtMs > 0L -> snapshot.phaseStartedAtMs
        snapshot.startedAtMs > 0L -> snapshot.startedAtMs
        else -> 0L
    }
    val elapsedMs = if (anchor > 0L && nowMs >= anchor) nowMs - anchor else 0L
    val lastRound = snapshot.lastRoundTiming
    val fallbackTopOps = if (lastRound == null && snapshot.taskOpTimings.isNotEmpty()) {
        snapshot.taskOpTimings.sortedWith(OP_TIMING_ORDER).take(LIVE_DEBUG_VISIBLE_ROUND_OPS)
    } else {
        emptyList()
    }
    val nativeRoundIndex = if (lastRound == null && fallbackTopOps.isNotEmpty()) {
        snapshot.totalRounds.takeIf { it > 0 } ?: snapshot.stepCount.takeIf { it > 0 }
    } else {
        null
    }
    val nativeRoundMs = if (lastRound == null && fallbackTopOps.isNotEmpty()) {
        snapshot.taskOpTimings
            .sumOf { if (it.exclMs.isFinite() && it.exclMs > 0.0) it.exclMs else 0.0 }
            .takeIf { it > 0.0 }
    } else {
        null
    }
    return LiveDebugUiState(
        phase = snapshot.phase,
        phaseElapsedMs = elapsedMs,
        fpsCurrent = snapshot.fps.current,
        fpsAvg = snapshot.fps.avg,
        hasFps = snapshot.fps.hasSamples,
        biteCc = snapshot.biteCc,
        goldRatio = snapshot.goldRatio,
        recentCasts = snapshot.recentCastResults.takeLast(maxRecentCasts.coerceAtLeast(1)).asReversed(),
        roundIndex = lastRound?.roundIndex?.takeIf { it > 0 } ?: nativeRoundIndex,
        roundMs = lastRound?.roundMs?.takeIf { it.isFinite() && it >= 0.0 } ?: nativeRoundMs,
        slowRound = lastRound?.slowRound == true,
        isNativeNodeTimingFallback = lastRound == null && fallbackTopOps.isNotEmpty(),
        roundTopOps = lastRound?.topOps(LIVE_DEBUG_VISIBLE_ROUND_OPS) ?: fallbackTopOps,
        hasMetrics = snapshot.hasMetrics,
    )
}

/** 格式化阶段耗时（例如 `0.8s`、`14.2s`、`2m 05s`）。 */
fun formatLiveDebugElapsed(elapsedMs: Long): String {
    val safeMs = elapsedMs.coerceAtLeast(0L)
    val totalSecs = safeMs / 1000L
    if (totalSecs < 60L) {
        return String.format(Locale.US, "%.1fs", safeMs / 1000.0)
    }
    val mins = totalSecs / 60L
    val secs = totalSecs % 60L
    return String.format(Locale.US, "%dm %02ds", mins, secs)
}

/** 格式化单轮与单操作耗时（例如 `38ms`、`120ms`、`1.23s`）。 */
fun formatLiveDebugRoundMs(ms: Double): String {
    val safe = if (ms.isFinite() && ms >= 0.0) ms else 0.0
    return if (safe >= 1000.0) {
        String.format(Locale.US, "%.2fs", safe / 1000.0)
    } else {
        String.format(Locale.US, "%.0fms", safe)
    }
}

/**
 * 悬浮窗实时调试内容区：
 * - 仅当 [active] 为 `true`（页签处于实时调试且悬浮窗未收起/未退后台）时才以约 4Hz 采样 [metricsFlow]；
 * - 一旦 [active] 变为 `false`，`LaunchedEffect` 立即取消，停止一切订阅与定时刷新。
 */
@Composable
internal fun LiveDebugPanelContent(
    active: Boolean,
    metricsFlow: StateFlow<LiveRunMetricsSnapshot> = LiveRunMetricsBus.state,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    var uiState by remember { mutableStateOf(LiveDebugUiState()) }

    LaunchedEffect(active, metricsFlow) {
        if (!active) return@LaunchedEffect
        val throttler = LiveDebugThrottler(LIVE_DEBUG_REFRESH_INTERVAL_MS)
        var lastEmitMonoMs = Long.MIN_VALUE
        var hasEmitted = false
        metricsFlow.collectLatest { snapshot ->
            val monoNow = System.nanoTime() / 1_000_000L
            if (!hasEmitted || throttler.shouldEmit(monoNow)) {
                uiState = buildLiveDebugUiState(snapshot, System.currentTimeMillis())
                lastEmitMonoMs = monoNow
                hasEmitted = true
            } else {
                val waitMs = (LIVE_DEBUG_REFRESH_INTERVAL_MS - (monoNow - lastEmitMonoMs))
                    .coerceAtLeast(1L)
                delay(waitMs)
                val afterMono = System.nanoTime() / 1_000_000L
                throttler.shouldEmit(afterMono, force = true)
                uiState = buildLiveDebugUiState(snapshot, System.currentTimeMillis())
                lastEmitMonoMs = afterMono
            }
            // 仅在存在活动阶段时按 4Hz 推进阶段耗时显示；空闲态完全挂起，零额外唤醒。
            while (isActive && snapshot.phase != null) {
                delay(LIVE_DEBUG_REFRESH_INTERVAL_MS)
                val tickMono = System.nanoTime() / 1_000_000L
                throttler.shouldEmit(tickMono, force = true)
                uiState = buildLiveDebugUiState(snapshot, System.currentTimeMillis())
                lastEmitMonoMs = tickMono
            }
        }
    }

    Column(
        modifier = modifier
            .fillMaxSize()
            .background(scheme.surface.copy(alpha = 0.90f))
            .padding(8.dp),
        verticalArrangement = Arrangement.spacedBy(5.dp),
    ) {
        // 1. 当前阶段 + 阶段耗时
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = formatLivePhaseLabel(uiState.phase, allowRawInternalKey = true)
                    ?: stringResource(R.string.live_debug_stage_idle),
                style = MaterialTheme.typography.labelSmall.copy(
                    fontWeight = FontWeight.SemiBold,
                    fontFamily = FontFamily.Monospace,
                ),
                color = scheme.primary,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            Text(
                text = if (uiState.phase != null) {
                    formatLiveDebugElapsed(uiState.phaseElapsedMs)
                } else {
                    "--"
                },
                style = MaterialTheme.typography.labelSmall.copy(
                    fontFamily = FontFamily.Monospace,
                    fontSize = 10.sp,
                ),
                color = scheme.onSurfaceVariant,
            )
        }

        // 2. FPS 与关键视觉分数行
        Row(
            modifier = Modifier.fillMaxWidth(),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            val fpsText = if (uiState.hasFps) {
                stringResource(
                    R.string.live_debug_fps_fmt,
                    String.format(Locale.US, "%.1f", uiState.fpsCurrent),
                    String.format(Locale.US, "%.1f", uiState.fpsAvg),
                )
            } else {
                stringResource(R.string.live_debug_fps_empty)
            }
            Text(
                text = fpsText,
                style = MaterialTheme.typography.labelSmall.copy(
                    fontFamily = FontFamily.Monospace,
                    fontSize = 10.sp,
                ),
                color = scheme.onSurface,
                maxLines = 1,
            )
            uiState.biteCc?.let { cc ->
                Text(
                    text = String.format(Locale.US, "cc=%.2f", cc),
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontFamily = FontFamily.Monospace,
                        fontSize = 10.sp,
                    ),
                    color = MaaTheme.palette.info.content,
                    maxLines = 1,
                )
            }
        }

        // 2.5 当前轮耗时与 Top-3 慢操作（无数据时自然隐藏不占空间）
        val roundIndex = uiState.roundIndex
        if (roundIndex != null || uiState.roundTopOps.isNotEmpty()) {
            HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))
            if (roundIndex != null) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(
                            if (uiState.isNativeNodeTimingFallback) {
                                R.string.live_debug_native_nodes_header_fmt
                            } else {
                                R.string.live_debug_round_header_fmt
                            },
                            roundIndex,
                            formatLiveDebugRoundMs(uiState.roundMs ?: 0.0),
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFamily = FontFamily.Monospace,
                            fontWeight = FontWeight.SemiBold,
                            fontSize = 10.sp,
                        ),
                        color = if (uiState.slowRound) MaaTheme.palette.warning.content else scheme.onSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    if (uiState.slowRound) {
                        Text(
                            text = stringResource(R.string.live_debug_round_slow_badge),
                            style = MaterialTheme.typography.labelSmall.copy(
                                fontFamily = FontFamily.Monospace,
                                fontWeight = FontWeight.Bold,
                                fontSize = 9.sp,
                            ),
                            color = scheme.error,
                            maxLines = 1,
                        )
                    }
                }
            }
            uiState.roundTopOps.forEach { op ->
                val opLabel = if (op.tag.isNotBlank() && op.tag != op.cat) "${op.cat}/${op.tag}" else op.cat
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = opLabel,
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFamily = FontFamily.Monospace,
                            fontSize = 10.sp,
                        ),
                        color = scheme.onSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f),
                    )
                    Text(
                        text = String.format(Locale.US, "%s (%d)", formatLiveDebugRoundMs(op.exclMs), op.count),
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFamily = FontFamily.Monospace,
                            fontSize = 10.sp,
                        ),
                        color = scheme.onSurface,
                        maxLines = 1,
                    )
                }
            }
        }

        HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.5f))

        // 3. 最近 N 次抛竿结果
        Text(
            text = stringResource(R.string.live_debug_recent_casts_title),
            style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
            color = scheme.onSurfaceVariant,
        )

        if (uiState.recentCasts.isEmpty()) {
            Box(
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f),
                contentAlignment = Alignment.Center,
            ) {
                Text(
                    text = stringResource(R.string.live_debug_recent_casts_empty),
                    style = MaterialTheme.typography.labelSmall.copy(fontSize = 10.sp),
                    color = scheme.onSurfaceVariant,
                )
            }
        } else {
            Column(
                modifier = Modifier
                    .fillMaxWidth()
                    .weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                uiState.recentCasts.forEachIndexed { idx, cast ->
                    val label = formatCastResultLabel(cast)
                    val toneColor = when (cast.outcome) {
                        "catch" -> if (cast.isRadiant) MaaTheme.palette.warning.content else MaaTheme.palette.success.content
                        else -> scheme.error
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            text = "#${idx + 1} $label",
                            style = MaterialTheme.typography.labelSmall.copy(
                                fontFamily = FontFamily.Monospace,
                                fontSize = 10.sp,
                            ),
                            color = toneColor,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                    }
                }
            }
        }
    }
}

/** 悬浮窗顶栏/角标一键切换「小地图 / 实时调试」胶囊按钮。 */
@Composable
internal fun LiveDebugTabTogglePill(
    activeTab: FloatingOverlayTab,
    onToggle: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val isDebug = activeTab == FloatingOverlayTab.LIVE_DEBUG
    val label = stringResource(
        if (isDebug) R.string.live_debug_tab_minimap else R.string.live_debug_tab_debug,
    )
    Surface(
        onClick = onToggle,
        shape = RoundedCornerShape(999.dp),
        color = if (isDebug) {
            MaterialTheme.colorScheme.primaryContainer
        } else {
            MaterialTheme.colorScheme.surfaceContainerHigh
        },
        modifier = modifier.height(20.dp),
    ) {
        Box(
            modifier = Modifier
                .clip(RoundedCornerShape(999.dp))
                .padding(horizontal = 6.dp),
            contentAlignment = Alignment.Center,
        ) {
            Text(
                text = label,
                style = MaterialTheme.typography.labelSmall.copy(
                    fontSize = 10.sp,
                    fontWeight = FontWeight.SemiBold,
                ),
                color = if (isDebug) {
                    MaterialTheme.colorScheme.onPrimaryContainer
                } else {
                    MaterialTheme.colorScheme.onSurfaceVariant
                },
                maxLines = 1,
            )
        }
    }
}

@Composable
private fun formatCastResultLabel(cast: RecentCastResult): String = when (cast.outcome) {
    "catch" -> {
        val base = cast.fishName ?: stringResource(R.string.live_debug_cast_catch)
        if (cast.isRadiant) {
            stringResource(R.string.live_debug_cast_radiant_fmt, base)
        } else {
            base
        }
    }
    "escaped" -> stringResource(R.string.live_debug_cast_escaped)
    "bite_timeout" -> stringResource(R.string.live_debug_cast_bite_timeout)
    "reel_timeout" -> stringResource(R.string.live_debug_cast_reel_timeout)
    "timeout" -> stringResource(R.string.live_debug_cast_timeout)
    else -> cast.outcome
}
