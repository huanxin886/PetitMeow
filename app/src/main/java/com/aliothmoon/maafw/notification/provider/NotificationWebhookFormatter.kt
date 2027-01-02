package com.aliothmoon.maafw.notification.provider

import com.aliothmoon.maafw.notification.NotificationReport
import com.aliothmoon.maafw.notification.NotificationTextSanitizer
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject

/**
 * CustomWebhook 单次扫描 JSON 安全模板引擎。
 *
 * 彻底修复旧版 `CustomWebhookProvider` 顺序 `.replace()` 漏转义 `"`、`\`、`\t`
 * 及正文含 `{time}` 时被二次展开的缺陷，并新增 `{status}` / `{severity}` / `{event_type}` /
 * `{summary_json}` / `{report_json}` 占位符。
 */
object NotificationWebhookFormatter {

    private const val CUSTOM_WEBHOOK_MAX_BYTES = 64 * 1024
    private val WEBHOOK_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss", Locale.US)

    fun renderCustomWebhookBody(
        template: String,
        report: NotificationReport,
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String {
        val (plainTitle, plainContent) = report.toPlainText(zoneId)
        val rawTitle = if (!report.customRenderedTitle.isNullOrBlank()) {
            plainTitle
        } else {
            "${report.effectiveBrandPrefix()} $plainTitle"
        }
        val prefixedTitle = NotificationTextSanitizer.sanitizeHeaderLine(rawTitle, 160)
        val formattedTime = Instant.ofEpochMilli(report.timestampMs).atZone(zoneId).format(WEBHOOK_TIME_FMT)
        val statusCode = report.status.name.lowercase(Locale.US)
        val severityCode = report.severity.name.lowercase(Locale.US)
        val brand = report.effectiveBrand()
        val taskName = report.taskRef?.displayName.orEmpty()
        val domain = report.taskRef?.domain.orEmpty()
        val timingSummary = report.timingSummary.orEmpty()
        val batterySummary = report.deviceBattery?.let { NotificationReport.formatBattery(it, report.labels) }.orEmpty()

        val summaryJson = buildSummaryJson(report, zoneId).toString()
        val reportJson = buildReportJson(report, zoneId, includeLogs = true).toString()

        val expanded = expandSinglePass(
            template = template,
            stringValues = mapOf(
                "{title}" to prefixedTitle,
                "{content}" to plainContent,
                "{time}" to formattedTime,
                "{status}" to statusCode,
                "{severity}" to severityCode,
                "{event_type}" to statusCode,
                "{brand}" to brand,
                "{task_name}" to taskName,
                "{domain}" to domain,
                "{timing_summary}" to timingSummary,
                "{battery}" to batterySummary,
            ),
            rawJsonValues = mapOf(
                "{summary_json}" to summaryJson,
                "{report_json}" to reportJson,
            ),
        )
        if (expanded.encodeToByteArray().size <= CUSTOM_WEBHOOK_MAX_BYTES) return expanded

        // 超出 64 KB 防呆阈值时：先裁剪日志尾部再重渲染，保证 JSON 语法仍然合法完整
        val compactReport = report.copy(logTail = report.logTail.takeLast(10))
        val (_, compactContent) = compactReport.toPlainText(zoneId)
        val compactReportJson = buildReportJson(compactReport, zoneId, includeLogs = false).toString()
        return expandSinglePass(
            template = template,
            stringValues = mapOf(
                "{title}" to prefixedTitle,
                "{content}" to NotificationTextSanitizer.safeTruncateUtf8(compactContent, CUSTOM_WEBHOOK_MAX_BYTES / 2),
                "{time}" to formattedTime,
                "{status}" to statusCode,
                "{severity}" to severityCode,
                "{event_type}" to statusCode,
                "{brand}" to brand,
                "{task_name}" to taskName,
                "{domain}" to domain,
                "{timing_summary}" to timingSummary,
                "{battery}" to batterySummary,
            ),
            rawJsonValues = mapOf(
                "{summary_json}" to summaryJson,
                "{report_json}" to compactReportJson,
            ),
        )
    }

    /** 兼容旧版 `CustomWebhookProvider.send(title, content)` 的单次扫描 JSON 安全替换。 */
    fun renderLegacyWebhookBody(
        template: String,
        title: String,
        content: String,
        timestampMs: Long = System.currentTimeMillis(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): String {
        val safeTitle = NotificationTextSanitizer.sanitizeHeaderLine(title, 200)
        val safeContent = NotificationTextSanitizer.sanitizeMultiline(content, CUSTOM_WEBHOOK_MAX_BYTES / 2)
        val formattedTime = Instant.ofEpochMilli(timestampMs).atZone(zoneId).format(WEBHOOK_TIME_FMT)
        return expandSinglePass(
            template = template,
            stringValues = mapOf(
                "{title}" to safeTitle,
                "{content}" to safeContent,
                "{time}" to formattedTime,
            ),
            rawJsonValues = emptyMap(),
        )
    }

    internal fun expandSinglePass(
        template: String,
        stringValues: Map<String, String>,
        rawJsonValues: Map<String, String>,
    ): String {
        if ('{' !in template) return template
        val out = StringBuilder(template.length + 128)
        var i = 0
        val n = template.length
        while (i < n) {
            if (template[i] == '{') {
                val close = template.indexOf('}', i + 1)
                if (close > i) {
                    val token = template.substring(i, close + 1)
                    val strVal = stringValues[token]
                    if (strVal != null) {
                        out.append(NotificationTextSanitizer.escapeJsonStringContent(strVal))
                        i = close + 1
                        continue
                    }
                    val jsonVal = rawJsonValues[token]
                    if (jsonVal != null) {
                        out.append(jsonVal)
                        i = close + 1
                        continue
                    }
                }
            }
            out.append(template[i])
            i++
        }
        return out.toString()
    }

    private fun buildSummaryJson(report: NotificationReport, zoneId: ZoneId): JsonObject = buildJsonObject {
        put("status", report.status.name.lowercase(Locale.US))
        put("severity", report.severity.name.lowercase(Locale.US))
        put("brand", report.effectiveBrand())
        put("date_prefix", report.datePrefix)
        put("title", NotificationTextSanitizer.sanitizeInline(report.title, 140))
        put("summary", NotificationTextSanitizer.sanitizeMultiline(report.summary, 500))
        report.profileName?.let { put("profile", NotificationTextSanitizer.sanitizeInline(it, 60)) }
        report.timingSummary?.takeIf(String::isNotBlank)?.let {
            put("timing_summary", NotificationTextSanitizer.sanitizeInline(it, 180))
        }
        report.timing?.let { t ->
            put("duration_secs", t.durationSecs)
            put("time_range", NotificationReport.formatTimeRange(t, zoneId))
        }
        report.deviceBattery?.let { bat ->
            put("battery_pct", bat.percent.coerceIn(0, 100))
            bat.charging?.let { put("battery_charging", it) }
        }
        report.tasks?.let { ts ->
            putJsonObject("tasks") {
                put("total", ts.total)
                put("succeeded", ts.succeeded)
                put("failed", ts.failed)
                put("cancelled", ts.cancelled)
            }
        }
        report.fishingSummary?.let { fish ->
            putJsonObject("fishing") {
                put("sessions", fish.sessions)
                put("duration_secs", fish.durationSecs)
                put("casts", fish.casts)
                put("catches", fish.catches)
                put("catch_rate_pct", fish.catchRatePct.takeIf(Double::isFinite) ?: 0.0)
                put("catches_per_hour", fish.catchesPerHour.takeIf(Double::isFinite) ?: 0.0)
                put("gold", fish.goldCount)
                put("purple", fish.purpleCount)
                put("normal", fish.normalCount)
                put("radiant", fish.radiantCount)
                fish.profitEstimate?.let { profit ->
                    put("direct_weighted_coins", profit.directWeightedCoins)
                    profit.soupStrategyWeightedCoins?.let { put("soup_weighted_coins", it) }
                }
            }
        }
    }

    private fun buildReportJson(
        report: NotificationReport,
        zoneId: ZoneId,
        includeLogs: Boolean,
    ): JsonObject = buildJsonObject {
        put("event_type", report.status.name.lowercase(Locale.US))
        put("status", report.status.name.lowercase(Locale.US))
        put("severity", report.severity.name.lowercase(Locale.US))
        put("brand", report.effectiveBrand())
        put("status_label", report.statusLabel)
        put("date_prefix", report.datePrefix)
        put("timestamp_ms", report.timestampMs)
        put("title", NotificationTextSanitizer.sanitizeInline(report.title, 140))
        put("summary", NotificationTextSanitizer.sanitizeMultiline(report.summary, 600))
        put("compact", report.compact)
        report.profileName?.let { put("profile", NotificationTextSanitizer.sanitizeInline(it, 60)) }
        report.timingSummary?.takeIf(String::isNotBlank)?.let {
            put("timing_summary", NotificationTextSanitizer.sanitizeInline(it, 180))
        }
        report.timing?.let { t ->
            putJsonObject("timing") {
                put("started_at_ms", t.startedAtMs)
                put("ended_at_ms", t.endedAtMs)
                put("duration_secs", t.durationSecs)
                put("time_range", NotificationReport.formatTimeRange(t, zoneId))
                put("crosses_calendar_day", t.crossesCalendarDay)
            }
        }
        report.deviceBattery?.let { bat ->
            putJsonObject("device_battery") {
                put("percent", bat.percent.coerceIn(0, 100))
                bat.charging?.let { put("charging", it) }
            }
        }
        report.tasks?.let { ts ->
            putJsonObject("tasks") {
                put("total", ts.total)
                put("succeeded", ts.succeeded)
                put("failed", ts.failed)
                put("cancelled", ts.cancelled)
                ts.currentTaskName?.let { put("current_task", NotificationTextSanitizer.sanitizeInline(it, 80)) }
                putJsonArray("items") {
                    ts.items.take(25).forEach { item ->
                        addJsonObject {
                            put("name", NotificationTextSanitizer.sanitizeInline(item.name, 80))
                            put("success", item.success)
                            item.detail?.let { put("detail", NotificationTextSanitizer.sanitizeInline(it, 120)) }
                        }
                    }
                }
            }
        }
        report.fishingSummary?.let { fish ->
            putJsonObject("fishing") {
                put("duration_secs", fish.durationSecs)
                put("sessions", fish.sessions)
                put("casts", fish.casts)
                put("catches", fish.catches)
                put("escaped", fish.escaped)
                put("bite_timeouts", fish.biteTimeouts)
                put("reel_timeouts", fish.reelTimeouts)
                put("timeouts", fish.timeouts)
                put("eats", fish.eats)
                put("catches_per_hour", fish.catchesPerHour.takeIf(Double::isFinite) ?: 0.0)
                put("catch_rate_pct", fish.catchRatePct.takeIf(Double::isFinite) ?: 0.0)
                put("gold", fish.goldCount)
                put("purple", fish.purpleCount)
                put("normal", fish.normalCount)
                put("unknown", fish.unknownCount)
                put("gold_shadow", fish.goldShadowCount)
                put("radiant", fish.radiantCount)
                put("new_catches", fish.newCount)
                put("unidentified", fish.unidentifiedCount)
                putJsonArray("rare_species") {
                    fish.rareSpecies.forEach { sp ->
                        addJsonObject {
                            put("name", NotificationTextSanitizer.sanitizeInline(sp.name, 40))
                            put("rarity", sp.rarity)
                            put("count", sp.count)
                            put("radiant_count", sp.radiantCount)
                        }
                    }
                }
                fish.profitEstimate?.let { profit ->
                    putJsonObject("profit_estimate") {
                        put("direct_weighted_coins", profit.directWeightedCoins)
                        profit.soupStrategyWeightedCoins?.let { put("soup_strategy_weighted_coins", it) }
                        put("soup_pot_count", profit.soupPotCount)
                        put("unpriced_count", profit.unpricedCount)
                        put("excluded_radiant_count", profit.excludedRadiantCount)
                        put("disclaimer", profit.disclaimer ?: report.labels.defaultProfitDisclaimer)
                    }
                }
                fish.stopOrInterruptReason?.let { put("stop_or_interrupt_reason", it) }
                fish.note?.let { put("note", it) }
            }
        }
        report.alertDetail?.let { put("alert_detail", NotificationTextSanitizer.sanitizeMultiline(it, 400)) }
        val logs = NotificationChannelFormatters.effectiveLogTail(report)
        if (includeLogs && logs.isNotEmpty()) {
            putJsonArray("log_tail") {
                logs.forEach { add(JsonPrimitive(NotificationTextSanitizer.sanitizeInline(it, 200))) }
            }
        }
    }
}
