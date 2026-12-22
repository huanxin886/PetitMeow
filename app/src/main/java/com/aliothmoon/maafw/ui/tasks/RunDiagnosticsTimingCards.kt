package com.aliothmoon.maafw.ui.tasks

import androidx.annotation.StringRes
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.runner.ModelTimingEntry
import com.aliothmoon.maafw.telemetry.RunTaskDiagnostic
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import io.github.huanxin886.petitmeow.core.logging.FishingFunnelSummary
import io.github.huanxin886.petitmeow.core.logging.ModelTimingSummary
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ORDER
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.RoundTimingSnapshot
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.github.huanxin886.petitmeow.core.logging.mergePositiveMin
import io.github.huanxin886.petitmeow.core.logging.weightedMergeP50
import java.util.Locale
import kotlin.math.max

/**
 * 在诊断报告头卡简洁展示本轮 `Trace ID`（前 8–12 位短码）与总轮次关联徽章，零弹窗、亮暗主题自适应。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun RunTraceCorrelationBadges(
    traceId: String?,
    totalRounds: Int = 0,
    modifier: Modifier = Modifier,
) {
    val shortId = TraceContext.shortTraceId(traceId, length = TraceContext.DEFAULT_SHORT_TRACE_LENGTH) ?: return
    FlowRow(
        modifier = modifier,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
        verticalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        val label = if (totalRounds > 0) {
            stringResource(R.string.diag_trace_total_rounds_fmt, shortId, totalRounds)
        } else {
            stringResource(R.string.diag_trace_id_badge_fmt, shortId)
        }
        TaskInlineBadge(
            label = label,
            contentColor = MaaTheme.palette.info.content,
            containerColor = MaaTheme.palette.info.container,
            monospace = true,
        )
    }
}

/**
 * 诊断面板「操作耗时剖析」可展开卡片（独立拆分以保持 `RunDiagnosticsSheet.kt` 精简）。
 * 按 `excl_ms` 占比条展示操作瓶颈（`capture`/`inference`/`ocr`/`navigation`/`action`/`sleep_wait` 等）+
 * `avg/p50/p95/max` + 慢轮明细与钓鱼漏斗，适配亮暗主题与窄屏布局且严禁弹窗。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun OperationTimingProfileCard(
    tasks: List<RunTaskDiagnostic>,
    liveLastRound: RoundTimingSnapshot? = null,
    liveTaskOpTimings: List<OpTimingEntry> = emptyList(),
    liveSlowRounds: List<RoundTimingSnapshot> = emptyList(),
    liveFishingFunnel: FishingFunnelSummary? = null,
    liveTotalRounds: Int = 0,
    traceId: String? = null,
    modifier: Modifier = Modifier,
) {
    val aggregated = remember(tasks, liveLastRound, liveTaskOpTimings, liveSlowRounds, liveFishingFunnel, liveTotalRounds) {
        aggregateOperationTimings(
            tasks = tasks,
            liveLastRound = liveLastRound,
            liveTaskOpTimings = liveTaskOpTimings,
            liveSlowRounds = liveSlowRounds,
            liveFishingFunnel = liveFishingFunnel,
            liveTotalRounds = liveTotalRounds,
        )
    }
    if (aggregated.ops.isEmpty() && aggregated.slowRounds.isEmpty() && aggregated.funnel?.hasAnyEvent != true) {
        return
    }
    val scheme = MaterialTheme.colorScheme
    val topOp = aggregated.ops.firstOrNull()
    val summaryText = when {
        topOp != null && aggregated.totalRounds > 0 -> stringResource(
            R.string.diag_op_timing_summary_fmt,
            "${stringResource(opCategoryLabelRes(topOp.cat))}/${topOp.tag}",
            formatCompactMillis(topOp.exclMs),
            aggregated.totalRounds,
        )
        topOp != null -> stringResource(
            R.string.diag_op_timing_summary_no_rounds_fmt,
            "${stringResource(opCategoryLabelRes(topOp.cat))}/${topOp.tag}",
            formatCompactMillis(topOp.exclMs),
        )
        else -> stringResource(
            R.string.diag_op_timing_rounds_badge_fmt,
            aggregated.totalRounds,
            aggregated.slowRounds.size,
        )
    }

    MaaCard(
        modifier = modifier.fillMaxWidth(),
        title = stringResource(R.string.diag_op_timing_title),
        collapsible = true,
        initiallyExpanded = false,
        summary = summaryText,
    ) {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            val shortTrace8 = TraceContext.shortTraceId(traceId, length = 8)
            if (aggregated.totalRounds > 0 || aggregated.slowRounds.isNotEmpty() || shortTrace8 != null) {
                FlowRow(
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    if (shortTrace8 != null) {
                        TaskInlineBadge(
                            label = stringResource(R.string.diag_trace_id_badge_fmt, shortTrace8),
                            contentColor = MaaTheme.palette.info.content,
                            containerColor = MaaTheme.palette.info.container,
                            monospace = true,
                        )
                    }
                    if (aggregated.totalRounds > 0 || aggregated.slowRounds.isNotEmpty()) {
                        TaskInlineBadge(
                            label = stringResource(
                                R.string.diag_op_timing_rounds_badge_fmt,
                                aggregated.totalRounds,
                                aggregated.slowRounds.size,
                            ),
                            contentColor = if (aggregated.slowRounds.isNotEmpty()) {
                                MaaTheme.palette.warning.content
                            } else {
                                scheme.onSurfaceVariant
                            },
                            containerColor = if (aggregated.slowRounds.isNotEmpty()) {
                                MaaTheme.palette.warning.container
                            } else {
                                scheme.surfaceContainerHigh
                            },
                            monospace = true,
                        )
                    }
                }
            }

            if (aggregated.ops.isNotEmpty()) {
                val totalExcl = aggregated.ops.sumOf { if (it.exclMs.isFinite() && it.exclMs > 0.0) it.exclMs else 0.0 }
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    aggregated.ops.take(MAX_VISIBLE_OP_ROWS).forEach { op ->
                        val share = safeShareFraction(op.exclMs, totalExcl)
                        OperationTimingBarRow(
                            entry = op,
                            shareFraction = share,
                        )
                    }
                }
            }

            if (aggregated.slowRounds.isNotEmpty()) {
                HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.55f))
                Text(
                    text = stringResource(R.string.diag_op_timing_slow_rounds_title_fmt, aggregated.slowRounds.size),
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = MaaTheme.palette.warning.content,
                )
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    aggregated.slowRounds.takeLast(MAX_VISIBLE_SLOW_ROUNDS).asReversed().forEach { round ->
                        SlowRoundRow(round = round, shortTraceId = shortTrace8)
                    }
                }
            }

            aggregated.funnel?.takeIf { it.hasAnyEvent }?.let { funnel ->
                HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.55f))
                Text(
                    text = stringResource(R.string.diag_op_timing_funnel_title),
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = scheme.onSurface,
                )
                Text(
                    text = stringResource(
                        R.string.diag_op_timing_funnel_line_fmt,
                        funnel.casts,
                        funnel.catches,
                        funnel.preBiteEscape,
                        funnel.hookedLost,
                        funnel.emptyCasts,
                        funnel.verifyRejects,
                        funnel.aimCancels,
                    ),
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontFamily = FontFamily.Monospace,
                        lineHeight = 16.sp,
                    ),
                    color = scheme.onSurfaceVariant,
                )
            }
        }
    }
}

/** 诊断面板「模型推理分桶耗时」可展开卡片（修复既有 `modelTimings` 零展示断链）。 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun ModelTimingBucketsCard(
    tasks: List<RunTaskDiagnostic>,
    liveModelTimings: List<ModelTimingEntry> = emptyList(),
    modifier: Modifier = Modifier,
) {
    val buckets = remember(tasks, liveModelTimings) {
        aggregateModelTimings(tasks, liveModelTimings)
    }
    if (buckets.isEmpty()) return

    val scheme = MaterialTheme.colorScheme
    val topModel = buckets.first()
    val totalMs = buckets.sumOf { if (it.totalMs.isFinite() && it.totalMs > 0.0) it.totalMs else 0.0 }
    val summaryText = stringResource(
        R.string.diag_model_timing_summary_fmt,
        buckets.size,
        "${topModel.model} (${formatCompactMillis(topModel.totalMs)})",
    )

    MaaCard(
        modifier = modifier.fillMaxWidth(),
        title = stringResource(R.string.diag_model_timing_title),
        collapsible = true,
        initiallyExpanded = false,
        summary = summaryText,
    ) {
        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
            buckets.take(MAX_VISIBLE_MODEL_ROWS).forEach { bucket ->
                val share = safeShareFraction(bucket.totalMs, totalMs)
                val accent = MaaTheme.palette.violet.content
                Column(verticalArrangement = Arrangement.spacedBy(3.dp)) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        Text(
                            text = bucket.model.ifBlank { "-" },
                            style = MaterialTheme.typography.bodySmall.copy(
                                fontFamily = FontFamily.Monospace,
                                fontWeight = FontWeight.SemiBold,
                            ),
                            color = scheme.onSurface,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        Text(
                            text = "${formatCompactMillis(bucket.totalMs)} (${formatSharePct(share)})",
                            style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                            color = accent,
                            maxLines = 1,
                        )
                    }
                    ShareProgressBar(fraction = share, fillColor = accent)
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        bucket.ep?.takeIf(String::isNotBlank)?.let { ep ->
                            TaskInlineBadge(
                                label = ep,
                                contentColor = MaaTheme.palette.info.content,
                                containerColor = MaaTheme.palette.info.container,
                                monospace = true,
                            )
                        }
                        if (bucket.coldCalls > 0L) {
                            TaskInlineBadge(
                                label = stringResource(R.string.diag_model_timing_cold_badge_fmt, bucket.coldCalls),
                                contentColor = MaaTheme.palette.warning.content,
                                containerColor = MaaTheme.palette.warning.container,
                                monospace = true,
                            )
                        }
                        if (bucket.errors > 0L) {
                            TaskInlineBadge(
                                label = stringResource(R.string.diag_op_timing_err_badge_fmt, bucket.errors),
                                contentColor = scheme.onErrorContainer,
                                containerColor = scheme.errorContainer,
                                monospace = true,
                            )
                        }
                    }
                    Text(
                        text = stringResource(
                            R.string.diag_model_timing_metrics_fmt,
                            bucket.calls,
                            formatCompactMillis(bucket.avgMs),
                            formatCompactMillis(bucket.p50Ms),
                            formatCompactMillis(bucket.p95Ms),
                            formatCompactMillis(bucket.maxMs),
                        ),
                        style = MaterialTheme.typography.labelSmall.copy(
                            fontFamily = FontFamily.Monospace,
                            fontSize = 10.sp,
                        ),
                        color = scheme.onSurfaceVariant,
                    )
                }
            }
        }
    }
}

@Composable
private fun OperationTimingBarRow(
    entry: OpTimingEntry,
    shareFraction: Float,
) {
    val scheme = MaterialTheme.colorScheme
    val accent = opCategoryAccentColor(entry.cat)
    val catLabel = stringResource(opCategoryLabelRes(entry.cat))
    val displayTitle = if (entry.tag.isNotBlank() && entry.tag != entry.cat) {
        "$catLabel · ${entry.tag}"
    } else {
        catLabel
    }

    Column(verticalArrangement = Arrangement.spacedBy(3.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                text = displayTitle,
                style = MaterialTheme.typography.bodySmall.copy(fontWeight = FontWeight.Medium),
                color = scheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                modifier = Modifier.weight(1f),
            )
            if (entry.errors > 0L) {
                TaskInlineBadge(
                    label = stringResource(R.string.diag_op_timing_err_badge_fmt, entry.errors),
                    contentColor = scheme.onErrorContainer,
                    containerColor = scheme.errorContainer,
                    monospace = true,
                )
            }
            Text(
                text = "${formatCompactMillis(entry.exclMs)} (${formatSharePct(shareFraction)})",
                style = MaterialTheme.typography.labelSmall.copy(fontFamily = FontFamily.Monospace),
                color = accent,
                maxLines = 1,
            )
        }
        ShareProgressBar(fraction = shareFraction, fillColor = accent)
        Text(
            text = stringResource(
                R.string.diag_op_timing_row_metrics_fmt,
                entry.count,
                formatCompactMillis(entry.avgMs),
                formatCompactMillis(entry.p50Ms),
                formatCompactMillis(entry.p95Ms),
                formatCompactMillis(entry.maxMs),
            ),
            style = MaterialTheme.typography.labelSmall.copy(
                fontFamily = FontFamily.Monospace,
                fontSize = 10.sp,
            ),
            color = scheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun SlowRoundRow(round: RoundTimingSnapshot, shortTraceId: String? = null) {
    val scheme = MaterialTheme.colorScheme
    val topSummary = round.topOps(3).joinToString(" · ") { op ->
        "${op.tag.ifBlank { op.cat }} ${formatCompactMillis(op.exclMs)}"
    }
    val roundHeader = if (shortTraceId != null) {
        "${stringResource(R.string.diag_trace_round_assoc_fmt, shortTraceId, round.roundIndex)} · ${formatCompactMillis(round.roundMs)}"
    } else {
        stringResource(
            R.string.diag_op_timing_slow_round_item_fmt,
            round.roundIndex,
            formatCompactMillis(round.roundMs),
        )
    }
    Surface(
        shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        color = scheme.surfaceContainerLow,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
            verticalArrangement = Arrangement.spacedBy(2.dp),
        ) {
            Text(
                text = roundHeader,
                style = MaterialTheme.typography.labelSmall.copy(
                    fontFamily = FontFamily.Monospace,
                    fontWeight = FontWeight.SemiBold,
                ),
                color = MaaTheme.palette.warning.content,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            if (topSummary.isNotEmpty()) {
                Text(
                    text = topSummary,
                    style = MaterialTheme.typography.labelSmall.copy(
                        fontFamily = FontFamily.Monospace,
                        fontSize = 10.sp,
                    ),
                    color = scheme.onSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
            }
        }
    }
}

@Composable
private fun ShareProgressBar(
    fraction: Float,
    fillColor: Color,
    modifier: Modifier = Modifier,
) {
    val safeFraction = if (fraction.isFinite()) fraction.coerceIn(0f, 1f) else 0f
    Box(
        modifier = modifier
            .fillMaxWidth()
            .height(5.dp)
            .clip(RoundedCornerShape(999.dp))
            .background(MaterialTheme.colorScheme.surfaceContainerHighest),
    ) {
        if (safeFraction > 0f) {
            Box(
                modifier = Modifier
                    .fillMaxWidth(safeFraction.coerceAtLeast(0.02f))
                    .fillMaxHeight()
                    .clip(RoundedCornerShape(999.dp))
                    .background(fillColor),
            )
        }
    }
}

@Composable
private fun opCategoryAccentColor(cat: String): Color = when (cat) {
    "inference" -> MaaTheme.palette.violet.content
    "model_load" -> MaterialTheme.colorScheme.secondary
    "capture" -> MaaTheme.palette.info.content
    "ocr" -> MaterialTheme.colorScheme.tertiary
    "navigation", "camera_turn", "joystick_move" -> MaaTheme.palette.success.content
    "guard_overlay", "guard_network" -> MaterialTheme.colorScheme.error
    "sleep_wait" -> MaterialTheme.colorScheme.onSurfaceVariant
    "action", "touch", "dialogue", "auto_eat", "tool_switch", "phone_menu" -> MaaTheme.palette.warning.content
    else -> MaterialTheme.colorScheme.primary
}

@StringRes
internal fun opCategoryLabelRes(cat: String): Int = when (cat) {
    "round" -> R.string.diag_op_cat_round
    "capture" -> R.string.diag_op_cat_capture
    "inference" -> R.string.diag_op_cat_inference
    "model_load" -> R.string.diag_op_cat_model_load
    "ocr" -> R.string.diag_op_cat_ocr
    "navigation" -> R.string.diag_op_cat_navigation
    "camera_turn" -> R.string.diag_op_cat_camera_turn
    "joystick_move" -> R.string.diag_op_cat_joystick_move
    "touch" -> R.string.diag_op_cat_touch
    "guard_overlay" -> R.string.diag_op_cat_guard_overlay
    "guard_network" -> R.string.diag_op_cat_guard_network
    "dialogue" -> R.string.diag_op_cat_dialogue
    "auto_eat" -> R.string.diag_op_cat_auto_eat
    "tool_switch" -> R.string.diag_op_cat_tool_switch
    "phone_menu" -> R.string.diag_op_cat_phone_menu
    "sleep_wait" -> R.string.diag_op_cat_sleep_wait
    "action" -> R.string.diag_op_cat_action
    else -> R.string.diag_op_cat_other
}

private data class AggregatedOpProfile(
    val ops: List<OpTimingEntry>,
    val slowRounds: List<RoundTimingSnapshot>,
    val funnel: FishingFunnelSummary?,
    val totalRounds: Int,
)

private fun aggregateOperationTimings(
    tasks: List<RunTaskDiagnostic>,
    liveLastRound: RoundTimingSnapshot?,
    liveTaskOpTimings: List<OpTimingEntry>,
    liveSlowRounds: List<RoundTimingSnapshot>,
    liveFishingFunnel: FishingFunnelSummary?,
    liveTotalRounds: Int,
): AggregatedOpProfile {
    val byKey = LinkedHashMap<Pair<String, String>, OpTimingEntry>()
    val slowRounds = ArrayList<RoundTimingSnapshot>()
    var totalRounds = 0
    var mergedFunnel: FishingFunnelSummary? = null

    for (task in tasks) {
        totalRounds += task.totalRounds.coerceAtLeast(0)
        slowRounds += task.slowRounds
        task.fishingFunnel?.let { f ->
            mergedFunnel = mergedFunnel?.let { prev ->
                prev.copy(
                    casts = prev.casts + f.casts,
                    catches = prev.catches + f.catches,
                    preBiteEscape = prev.preBiteEscape + f.preBiteEscape,
                    hookedLost = prev.hookedLost + f.hookedLost,
                    emptyCasts = prev.emptyCasts + f.emptyCasts,
                    verifyRejects = prev.verifyRejects + f.verifyRejects,
                    aimCancels = prev.aimCancels + f.aimCancels,
                )
            } ?: f
        }
        for (op in task.opTimings) {
            val key = op.cat to op.tag
            val prev = byKey[key]
            byKey[key] = if (prev == null) {
                op
            } else {
                val calls = prev.count + op.count
                val total = prev.totalMs + op.totalMs
                prev.copy(
                    count = calls,
                    errors = prev.errors + op.errors,
                    coldCalls = prev.coldCalls + op.coldCalls,
                    totalMs = total,
                    exclMs = prev.exclMs + op.exclMs,
                    avgMs = if (calls > 0L) total / calls else 0.0,
                    p50Ms = weightedMergeP50(prev.p50Ms, prev.count, op.p50Ms, op.count),
                    p95Ms = max(prev.p95Ms, op.p95Ms),
                    maxMs = max(prev.maxMs, op.maxMs),
                    ep = op.ep ?: prev.ep,
                )
            }
        }
    }

    val ops = when {
        byKey.isNotEmpty() -> byKey.values.sortedWith(OP_TIMING_ORDER)
        liveTaskOpTimings.isNotEmpty() -> liveTaskOpTimings.sortedWith(OP_TIMING_ORDER)
        else -> liveLastRound?.ops.orEmpty().sortedWith(OP_TIMING_ORDER)
    }
    if (slowRounds.isEmpty() && liveSlowRounds.isNotEmpty()) {
        slowRounds += liveSlowRounds
    }
    if (mergedFunnel == null && liveFishingFunnel != null) {
        mergedFunnel = liveFishingFunnel
    }
    if (totalRounds == 0) {
        totalRounds = max(liveTotalRounds, liveLastRound?.roundIndex ?: 0)
    }
    return AggregatedOpProfile(
        ops = ops,
        slowRounds = slowRounds,
        funnel = mergedFunnel,
        totalRounds = totalRounds,
    )
}

private fun aggregateModelTimings(
    tasks: List<RunTaskDiagnostic>,
    liveModelTimings: List<ModelTimingEntry>,
): List<ModelTimingSummary> {
    val byKey = LinkedHashMap<String, ModelTimingSummary>()
    val persisted = tasks.flatMap { it.modelTimings }
    val source = if (persisted.isNotEmpty()) {
        persisted
    } else {
        liveModelTimings.map { it.toSummary() }
    }
    for (entry in source) {
        val key = entry.bucketKey
        val prev = byKey[key]
        byKey[key] = if (prev == null) {
            entry
        } else {
            val calls = prev.calls + entry.calls
            val total = prev.totalMs + entry.totalMs
            prev.copy(
                calls = calls,
                errors = prev.errors + entry.errors,
                coldCalls = prev.coldCalls + entry.coldCalls,
                avgMs = if (calls > 0L) total / calls else 0.0,
                p50Ms = weightedMergeP50(prev.p50Ms, prev.calls, entry.p50Ms, entry.calls),
                p95Ms = max(prev.p95Ms, entry.p95Ms),
                minMs = mergePositiveMin(prev.minMs, entry.minMs),
                maxMs = max(prev.maxMs, entry.maxMs),
                totalMs = total,
                ep = entry.ep ?: prev.ep,
                fallbackReason = entry.fallbackReason ?: prev.fallbackReason,
            )
        }
    }
    return byKey.values.sortedByDescending { it.totalMs }
}

private fun formatCompactMillis(ms: Double): String {
    val safe = if (ms.isFinite() && ms >= 0.0) ms else 0.0
    return if (safe >= 1000.0) {
        String.format(Locale.US, "%.2fs", safe / 1000.0)
    } else {
        String.format(Locale.US, "%.1fms", safe)
    }
}

internal fun safeShareFraction(part: Double, total: Double): Float {
    if (!part.isFinite() || !total.isFinite() || part <= 0.0 || total <= 0.0) return 0f
    val ratio = (part / total).toFloat()
    return if (ratio.isFinite()) ratio.coerceIn(0f, 1f) else 0f
}

internal fun formatSharePct(fraction: Float): String {
    val safe = if (fraction.isFinite()) fraction.coerceIn(0f, 1f) else 0f
    return String.format(Locale.US, "%.0f%%", safe * 100f)
}

private const val MAX_VISIBLE_OP_ROWS = 12
private const val MAX_VISIBLE_SLOW_ROUNDS = 5
private const val MAX_VISIBLE_MODEL_ROWS = 12
