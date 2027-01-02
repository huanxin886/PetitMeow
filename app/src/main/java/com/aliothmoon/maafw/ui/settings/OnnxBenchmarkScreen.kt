package com.aliothmoon.maafw.ui.settings

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.widget.Toast
import androidx.annotation.StringRes
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.ContentCopy
import androidx.compose.material.icons.outlined.Speed
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.material3.TopAppBarDefaults
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.benchmark.OnnxBenchmarkBridge
import com.aliothmoon.maafw.benchmark.OnnxBenchmarkCallResult
import com.aliothmoon.maafw.benchmark.OnnxBenchmarkGrade
import com.aliothmoon.maafw.benchmark.OnnxBenchmarkReport
import com.aliothmoon.maafw.benchmark.OnnxModelBenchmarkItem
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.theme.MaaTone
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaEmptyState
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import java.io.File
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * ONNX 模型推理基准测速界面：
 * 调用 [OnnxBenchmarkBridge.runBenchmark] 执行离线推理采样，展示综合 P50 档位与逐模型延迟明细，
 * 在原生 JNI 符号未就绪或缺少模型时提供清晰降级提示。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun OnnxBenchmarkScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    defaultModelsDir: String? = null,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val pagePad = MaaTheme.style.layout.pageHorizontalPadding

    val resolvedModelsDir = remember(defaultModelsDir) {
        if (!defaultModelsDir.isNullOrBlank()) {
            File(defaultModelsDir)
        } else {
            val piRoot = runCatching { File(AppPaths.ROOT, AppFiles.PI_DIR) }
                .getOrElse { File(context.getExternalFilesDir(null) ?: context.filesDir, AppFiles.PI_DIR) }
            OnnxBenchmarkBridge.resolveDefaultModelsDir(piRoot)
        }
    }

    var detectedModelCount by remember { mutableIntStateOf(0) }
    var threads by remember { mutableIntStateOf(OnnxBenchmarkBridge.DEFAULT_THREADS) }
    var warmup by remember { mutableIntStateOf(OnnxBenchmarkBridge.DEFAULT_WARMUP) }
    var runs by remember { mutableIntStateOf(OnnxBenchmarkBridge.DEFAULT_RUNS) }
    var running by remember { mutableStateOf(false) }
    var callResult by remember { mutableStateOf<OnnxBenchmarkCallResult?>(null) }

    LaunchedEffect(resolvedModelsDir) {
        detectedModelCount = withContext(Dispatchers.IO) {
            OnnxBenchmarkBridge.countOnnxFiles(resolvedModelsDir)
        }
    }

    val threadOptions = remember { listOf(1, 2, 4, 6, 8) }
    val warmupOptions = remember { listOf(1, 3, 5) }
    val runOptions = remember { listOf(10, 20, 50) }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                    titleContentColor = MaterialTheme.colorScheme.onBackground,
                ),
                title = {
                    Text(
                        text = stringResource(R.string.onnx_bench_title),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = MaaIcons.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                        )
                    }
                },
                actions = {
                    PetitHelpButton(workbenchId = "benchmark")
                },
            )
        },
    ) { innerPadding ->
        LazyColumn(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
            contentPadding = PaddingValues(
                start = pagePad,
                end = pagePad,
                top = MaaDesignTokens.Spacing.xs,
                bottom = MaaDesignTokens.Spacing.xl,
            ),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
        ) {
            item(key = "onnx_bench_config") {
                MaaCard(title = stringResource(R.string.onnx_bench_config_title)) {
                    Text(
                        text = stringResource(R.string.onnx_bench_subtitle),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Spacer(Modifier.height(4.dp))
                    Text(
                        text = stringResource(R.string.onnx_bench_models_dir_label),
                        style = MaterialTheme.typography.labelMedium,
                        fontWeight = FontWeight.SemiBold,
                    )
                    Text(
                        text = resolvedModelsDir.absolutePath,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                    Text(
                        text = if (detectedModelCount > 0) {
                            stringResource(R.string.onnx_bench_models_found_fmt, detectedModelCount)
                        } else {
                            stringResource(R.string.onnx_bench_models_empty_hint)
                        },
                        style = MaterialTheme.typography.labelSmall,
                        color = if (detectedModelCount > 0) {
                            MaaTheme.palette.success.content
                        } else {
                            MaterialTheme.colorScheme.error
                        },
                    )

                    HorizontalDivider(
                        modifier = Modifier.padding(vertical = 4.dp),
                        color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.5f),
                    )

                    BenchmarkOptionStrip(
                        label = stringResource(R.string.onnx_bench_threads_label),
                        options = threadOptions,
                        selected = threads,
                        enabled = !running,
                        onSelect = { threads = it },
                    )
                    BenchmarkOptionStrip(
                        label = stringResource(R.string.onnx_bench_warmup_label),
                        options = warmupOptions,
                        selected = warmup,
                        enabled = !running,
                        onSelect = { warmup = it },
                    )
                    BenchmarkOptionStrip(
                        label = stringResource(R.string.onnx_bench_runs_label),
                        options = runOptions,
                        selected = runs,
                        enabled = !running,
                        onSelect = { runs = it },
                    )

                    Spacer(Modifier.height(6.dp))
                    MaaButton(
                        onClick = {
                            if (running) return@MaaButton
                            running = true
                            scope.launch {
                                try {
                                    val res = withContext(Dispatchers.IO) {
                                        OnnxBenchmarkBridge.runBenchmark(
                                            modelsDir = resolvedModelsDir.absolutePath,
                                            threads = threads,
                                            warmup = warmup,
                                            runs = runs,
                                        )
                                    }
                                    callResult = res
                                } catch (e: CancellationException) {
                                    throw e
                                } finally {
                                    running = false
                                }
                            }
                        },
                        enabled = !running,
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        if (running) {
                            CircularProgressIndicator(
                                modifier = Modifier.size(16.dp),
                                strokeWidth = 2.dp,
                                color = MaterialTheme.colorScheme.onPrimary,
                            )
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.onnx_bench_action_running))
                        } else {
                            Icon(
                                imageVector = Icons.Outlined.Speed,
                                contentDescription = null,
                                modifier = Modifier.size(18.dp),
                            )
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.onnx_bench_action_start))
                        }
                    }
                }
            }

            when (val res = callResult) {
                null -> {
                    item(key = "onnx_bench_idle") {
                        MaaCard {
                            MaaEmptyState(
                                icon = Icons.Outlined.Speed,
                                title = stringResource(R.string.onnx_bench_title),
                                hint = stringResource(R.string.onnx_bench_empty_hint),
                            )
                        }
                    }
                }

                is OnnxBenchmarkCallResult.Unavailable -> {
                    item(key = "onnx_bench_unavailable") {
                        MaaCard(
                            title = stringResource(R.string.onnx_bench_unavailable_title),
                            trailing = {
                                MaaToneBadge(
                                    text = stringResource(R.string.onnx_bench_grade_unknown),
                                    tone = MaaTheme.palette.warning,
                                )
                            },
                        ) {
                            Text(
                                text = stringResource(R.string.onnx_bench_unavailable_desc_fmt, res.reason),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                }

                is OnnxBenchmarkCallResult.Failure -> {
                    item(key = "onnx_bench_failure") {
                        val errorTone = MaaTone(
                            content = MaterialTheme.colorScheme.onErrorContainer,
                            container = MaterialTheme.colorScheme.errorContainer,
                        )
                        MaaCard(
                            title = stringResource(R.string.onnx_bench_error_title),
                            trailing = {
                                MaaToneBadge(
                                    text = res.errorCode,
                                    tone = errorTone,
                                )
                            },
                        ) {
                            Text(
                                text = stringResource(R.string.onnx_bench_error_detail_fmt, res.errorCode, res.message),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.error,
                            )
                        }
                    }
                }

                is OnnxBenchmarkCallResult.Success -> {
                    item(key = "onnx_bench_summary") {
                        BenchmarkSummaryCard(
                            report = res.report,
                            onCopyJson = {
                                copyBenchmarkJson(context, res.rawJson)
                                Toast.makeText(
                                    context,
                                    context.getString(R.string.onnx_bench_copied_toast),
                                    Toast.LENGTH_SHORT,
                                ).show()
                            },
                        )
                    }
                    if (res.report.models.isNotEmpty()) {
                        item(key = "onnx_bench_models_header") {
                            Text(
                                text = stringResource(R.string.onnx_bench_models_section_title),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                        }
                        items(
                            items = res.report.models,
                            key = { "${it.modelKey}_${it.requestedBackend}" },
                        ) { modelItem ->
                            BenchmarkModelCard(item = modelItem)
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun BenchmarkOptionStrip(
    label: String,
    options: List<Int>,
    selected: Int,
    enabled: Boolean,
    onSelect: (Int) -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .horizontalScroll(rememberScrollState()),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(6.dp),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.width(82.dp),
        )
        options.forEach { value ->
            MaaChoiceChip(
                label = value.toString(),
                selected = selected == value,
                onClick = { if (enabled) onSelect(value) },
            )
        }
    }
}

@Composable
private fun BenchmarkSummaryCard(
    report: OnnxBenchmarkReport,
    onCopyJson: () -> Unit,
) {
    val palette = MaaTheme.palette
    val errorTone = MaaTone(
        content = MaterialTheme.colorScheme.onErrorContainer,
        container = MaterialTheme.colorScheme.errorContainer,
    )
    val gradeTone = when (report.grade) {
        OnnxBenchmarkGrade.EXCELLENT -> palette.success
        OnnxBenchmarkGrade.GOOD -> palette.info
        OnnxBenchmarkGrade.FAIR -> palette.warning
        OnnxBenchmarkGrade.SLOW -> errorTone
        OnnxBenchmarkGrade.UNKNOWN -> palette.neutral
    }

    MaaCard(
        title = stringResource(R.string.onnx_bench_summary_title),
        trailing = {
            MaaToneBadge(
                text = stringResource(gradeLabelRes(report.grade)),
                tone = gradeTone,
            )
        },
    ) {
        report.combinedP50Ms?.let { p50 ->
            Text(
                text = stringResource(R.string.onnx_bench_combined_p50_fmt, formatMs(p50)),
                style = MaterialTheme.typography.titleMedium.copy(fontFeatureSettings = "tnum"),
                fontWeight = FontWeight.Bold,
                color = MaterialTheme.colorScheme.primary,
            )
        }
        Text(
            text = stringResource(
                R.string.onnx_bench_counts_fmt,
                report.succeededCount,
                report.failedCount,
                report.warmup,
                report.iterations,
            ),
            style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Text(
            text = stringResource(
                R.string.onnx_bench_thresholds_fmt,
                formatMsShort(report.thresholds.excellentMs),
                formatMsShort(report.thresholds.goodMs),
                formatMsShort(report.thresholds.fairMs),
            ),
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
        Spacer(Modifier.height(4.dp))
        MaaOutlinedButton(
            onClick = onCopyJson,
            modifier = Modifier.fillMaxWidth(),
        ) {
            Icon(Icons.Outlined.ContentCopy, contentDescription = null, modifier = Modifier.size(16.dp))
            Spacer(Modifier.width(6.dp))
            Text(stringResource(R.string.onnx_bench_action_copy_json))
        }
    }
}

@Composable
private fun BenchmarkModelCard(item: OnnxModelBenchmarkItem) {
    val palette = MaaTheme.palette
    val errorTone = MaaTone(
        content = MaterialTheme.colorScheme.onErrorContainer,
        container = MaterialTheme.colorScheme.errorContainer,
    )
    val backendBadge = item.actualBackend.ifBlank { item.requestedBackend }.uppercase(Locale.ROOT).ifBlank { "CPU" }
    MaaCard(
        title = item.modelKey,
        trailing = {
            MaaToneBadge(
                text = if (item.ok) backendBadge else stringResource(R.string.onnx_bench_model_error_fmt, item.errorCode),
                tone = when {
                    !item.ok -> errorTone
                    item.fallbackToCpu -> palette.warning
                    else -> palette.info
                },
            )
        },
    ) {
        if (!item.ok) {
            Text(
                text = stringResource(R.string.onnx_bench_model_error_fmt, item.errorCode.ifBlank { "UNKNOWN" }),
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.error,
            )
        } else {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
            ) {
                BenchmarkMetricColumn(stringResource(R.string.onnx_bench_metric_load), "${formatMs(item.loadMs)} ms")
                BenchmarkMetricColumn(stringResource(R.string.onnx_bench_metric_p50), "${formatMs(item.p50Ms)} ms")
                BenchmarkMetricColumn(stringResource(R.string.onnx_bench_metric_p95), "${formatMs(item.p95Ms)} ms")
                BenchmarkMetricColumn(stringResource(R.string.onnx_bench_metric_mean), "${formatMs(item.meanMs)} ms")
            }
            Text(
                text = stringResource(
                    R.string.onnx_bench_metric_minmax_fmt,
                    formatMs(item.minMs),
                    formatMs(item.maxMs),
                    formatMs(item.p99Ms),
                ),
                style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
            if (item.fallbackToCpu) {
                Text(
                    text = stringResource(
                        R.string.onnx_bench_fallback_fmt,
                        item.fallbackReason.ifBlank { "cpu_fallback" },
                    ),
                    style = MaterialTheme.typography.labelSmall,
                    color = palette.warning.content,
                )
            }
        }
    }
}

@Composable
private fun BenchmarkMetricColumn(label: String, value: String) {
    Column(horizontalAlignment = Alignment.CenterHorizontally) {
        Text(
            text = value,
            style = MaterialTheme.typography.bodyMedium.copy(fontFeatureSettings = "tnum"),
            fontWeight = FontWeight.SemiBold,
        )
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@StringRes
private fun gradeLabelRes(grade: OnnxBenchmarkGrade): Int = when (grade) {
    OnnxBenchmarkGrade.EXCELLENT -> R.string.onnx_bench_grade_excellent
    OnnxBenchmarkGrade.GOOD -> R.string.onnx_bench_grade_good
    OnnxBenchmarkGrade.FAIR -> R.string.onnx_bench_grade_fair
    OnnxBenchmarkGrade.SLOW -> R.string.onnx_bench_grade_slow
    OnnxBenchmarkGrade.UNKNOWN -> R.string.onnx_bench_grade_unknown
}

private fun formatMs(value: Double): String = String.format(Locale.US, "%.2f", value)

private fun formatMsShort(value: Double): String =
    if (value == value.toLong().toDouble()) value.toLong().toString() else String.format(Locale.US, "%.1f", value)

private fun copyBenchmarkJson(context: Context, rawJson: String) {
    val cm = context.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return
    cm.setPrimaryClip(ClipData.newPlainText("onnx_benchmark_report", rawJson))
}
