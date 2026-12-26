package com.aliothmoon.maafw.capability

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportManifest
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.ObservabilityRedactor
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put
import java.io.File
import java.util.Locale
import java.util.zip.ZipFile

private val diagBundleJson = AppJson.Lenient

/** S0.5 统一诊断包 6 件核心文件清单。 */
internal val CORE_DIAGNOSTIC_BUNDLE_ENTRIES: List<String> = listOf(
    "manifest.json",
    "summary.txt",
    "events.jsonl",
    "progress.json",
    "display.json",
    "config.redacted.json",
)

/**
 * S0.5 6 件统一诊断包只读导出工具（`PermissionTier.READ_ONLY`）：
 * 委托既有 [com.aliothmoon.maafw.log.LogExportService.exportDiagnosticBundle] 落盘脱敏 ZIP，
 * 仅返回结构化清单摘要（6 件完整性、`display.json` 状态、dropped 计数与 SHA256/文件路径），严禁返回明文凭据。
 */
internal fun buildExportDiagnosticBundleTool(platform: CapabilityPlatform): CapabilityTool = CapabilityTool(
    name = "export_diagnostic_bundle",
    description = "Export a redacted 6-artifact diagnostic ZIP bundle into the app internal exports directory and return its manifest summary, display.json status, dropped counts, and SHA-256 checksums without exposing secrets.",
    category = ToolCategory.STATUS_AND_HEALTH,
    tier = PermissionTier.READ_ONLY,
    inputSchema = schemaObject(
        properties = mapOf(
            "scope" to propString(
                "Export scope: latest (default), latest_failure, auth_boot, or session (requires execution_id).",
                enumValues = listOf("latest", "latest_failure", "auth_boot", "session"),
            ),
            "execution_id" to propString(
                "Optional executionId or appSessionId; when provided, exports that specific session bundle.",
            ),
            "include_evidence" to propBool("Include redacted screenshot evidence if available (default true)."),
            "include_framework_logs" to propBool("Include time-windowed framework logs if available (default true)."),
        ),
    ),
    execute = { _, args -> catchingArgs { executeExportDiagnosticBundle(platform, args) } },
)

internal fun parseDiagnosticBundleScope(args: JsonObject): DiagnosticExportScope {
    val rawScope = args.optString("scope")?.trim()?.lowercase(Locale.ROOT)
    val executionId = (args.optString("execution_id") ?: args.optString("executionId"))
        ?.trim()
        ?.takeIf { it.isNotEmpty() }

    if (executionId != null) {
        if (rawScope != null && rawScope !in setOf("session", "latest", "current_run")) {
            throw IllegalArgumentException(
                "execution_id cannot be combined with scope='$rawScope'; omit scope or set scope='session'",
            )
        }
        return DiagnosticExportScope.Session(executionId)
    }

    return when (rawScope) {
        null, "", "latest", "current_run" -> DiagnosticExportScope.CurrentRun
        "latest_failure" -> DiagnosticExportScope.LatestFailure
        "auth_boot", "auth_and_boot" -> DiagnosticExportScope.AuthAndBoot
        "session" -> throw IllegalArgumentException("scope='session' requires a non-empty 'execution_id'")
        else -> throw IllegalArgumentException(
            "Invalid scope '$rawScope'; expected latest, latest_failure, auth_boot, or session",
        )
    }
}

private suspend fun executeExportDiagnosticBundle(
    platform: CapabilityPlatform,
    args: JsonObject,
): CapabilityResult {
    val scope = parseDiagnosticBundleScope(args)
    val includeEvidence = args.optBool("include_evidence", true)
    val includeFrameworkLogs = args.optBool("include_framework_logs", true)

    val zipFile = platform.exportDiagnosticBundle(
        scope = scope,
        includeEvidence = includeEvidence,
        includeFrameworkLogs = includeFrameworkLogs,
    ).getOrElse { err ->
        return CapabilityResult.Failure(
            code = "EXPORT_FAILED",
            message = ObservabilityRedactor.redactText(err.message ?: "Failed to export diagnostic bundle"),
        )
    }
    if (!zipFile.isFile) {
        return CapabilityResult.Failure(
            code = "EXPORT_FAILED",
            message = "Exported diagnostic bundle does not exist on disk",
        )
    }
    return withContext(Dispatchers.IO) {
        CapabilityResult.Success(summarizeDiagnosticBundleZip(zipFile))
    }
}

/** 只读解析已落盘的脱敏诊断 ZIP，生成结构化摘要；绝不输出任何明文日志或凭据。 */
internal fun summarizeDiagnosticBundleZip(zipFile: File): JsonObject {
    val zipBytes = zipFile.readBytes()
    val zipSha256 = DiagnosticExportFormatter.sha256Hex(zipBytes)

    var manifest: DiagnosticExportManifest? = null
    var manifestSha256: String? = null
    var manifestSizeBytes = 0L
    var displayJsonObj: JsonObject? = null
    val entryNames = LinkedHashSet<String>()

    ZipFile(zipFile).use { archive ->
        val entries = archive.entries()
        while (entries.hasMoreElements()) {
            val entry = entries.nextElement()
            if (!entry.isDirectory) {
                entryNames += entry.name
            }
        }
        archive.getEntry("manifest.json")?.let { manifestEntry ->
            val rawBytes = archive.getInputStream(manifestEntry).use { it.readBytes() }
            manifestSizeBytes = rawBytes.size.toLong()
            manifestSha256 = DiagnosticExportFormatter.sha256Hex(rawBytes)
            manifest = runCatching {
                diagBundleJson.decodeFromString(
                    DiagnosticExportManifest.serializer(),
                    rawBytes.toString(Charsets.UTF_8),
                )
            }.getOrNull()
        }
        archive.getEntry("display.json")?.let { displayEntry ->
            val rawText = archive.getInputStream(displayEntry).use { it.readBytes().toString(Charsets.UTF_8) }
            displayJsonObj = runCatching { diagBundleJson.parseToJsonElement(rawText).jsonObject }.getOrNull()
        }
    }

    val corePresent = CORE_DIAGNOSTIC_BUNDLE_ENTRIES.filter { it in entryNames }
    val coreMissing = CORE_DIAGNOSTIC_BUNDLE_ENTRIES.filter { it !in entryNames }
    val displayEntryMeta = manifest?.files?.firstOrNull { it.path == "display.json" }
    val displayMissingEntry = manifest?.missingFiles?.firstOrNull { it.path == "display.json" }
    val displayUnknownReason = displayJsonObj?.get("unknownReason")?.jsonPrimitive?.content
        ?.takeIf { it.isNotBlank() && it != "null" }
    val displayFallback = displayMissingEntry != null ||
        displayUnknownReason == "DISPLAY_DIAGNOSTICS_UNAVAILABLE"
    val displayObj = displayJsonObj?.get("display") as? JsonObject
    val windowObj = displayJsonObj?.get("window") as? JsonObject
    // 对齐 DisplayActualInfo.id 主字段，兼容旧 displayId 键并在 display 缺失时回退 window.displayId
    val displayId = runCatching {
        (displayObj?.get("id") as? JsonPrimitive)?.intOrNull
            ?: (displayObj?.get("displayId") as? JsonPrimitive)?.intOrNull
            ?: (windowObj?.get("displayId") as? JsonPrimitive)?.intOrNull
    }.getOrNull()

    return buildJsonObject {
        put("zip_path", zipFile.absolutePath)
        put("zip_name", zipFile.name)
        put("size_bytes", zipBytes.size.toLong())
        put("zip_sha256", zipSha256)
        put("total_entries", entryNames.size)
        put("core_artifacts_complete", coreMissing.isEmpty())
        put(
            "core_artifacts_present",
            buildJsonArray { corePresent.forEach { add(JsonPrimitive(it)) } },
        )
        put(
            "core_artifacts_missing",
            buildJsonArray { coreMissing.forEach { add(JsonPrimitive(it)) } },
        )
        put(
            "display_json_status",
            buildJsonObject {
                put("present", "display.json" in entryNames)
                put("fallback", displayFallback)
                put(
                    "mode",
                    displayJsonObj?.get("mode")?.jsonPrimitive?.content ?: "unknown",
                )
                put("display_id", displayId?.let { JsonPrimitive(it) } ?: JsonNull)
                put(
                    "display_generation",
                    displayJsonObj?.get("displayGeneration")?.jsonPrimitive?.longOrNull
                        ?.let { JsonPrimitive(it) } ?: JsonNull,
                )
                put(
                    "ready_for_business_input",
                    displayJsonObj?.get("readyForBusinessInput")?.jsonPrimitive?.booleanOrNull
                        ?.let { JsonPrimitive(it) } ?: JsonNull,
                )
                put(
                    "unknown_reason",
                    displayUnknownReason?.let { JsonPrimitive(ObservabilityRedactor.redactText(it)) } ?: JsonNull,
                )
                put("sha256", displayEntryMeta?.sha256?.let { JsonPrimitive(it) } ?: JsonNull)
                put("size_bytes", displayEntryMeta?.sizeBytes?.let { JsonPrimitive(it) } ?: JsonNull)
            },
        )
        val m = manifest
        if (m != null) {
            put("schema_version", m.schemaVersion)
            put("export_scope", m.exportScope)
            put("exported_at_utc", m.exportedAtUtc)
            put("app_session_id", m.appSessionId)
            put("execution_id", m.executionId?.let { JsonPrimitive(it) } ?: JsonNull)
            put("snapshot_revision", m.snapshotRevision?.let { JsonPrimitive(it) } ?: JsonNull)
            put("degraded", m.degraded)
            put(
                "degrade_reason",
                m.degradeReason?.let { JsonPrimitive(ObservabilityRedactor.redactText(it)) } ?: JsonNull,
            )
            put("event_count", m.eventCount)
            put(
                "dropped_counts",
                buildJsonObject {
                    put("dropped_metrics", m.droppedCounts.droppedMetrics)
                    put("dropped_non_critical", m.droppedCounts.droppedNonCritical)
                    put("over_budget_files", m.droppedCounts.overBudgetFiles)
                    put("skipped_unreadable_files", m.droppedCounts.skippedUnreadableFiles)
                    put("omitted_config_keys", m.droppedCounts.omittedConfigKeys)
                    put("rejected_unredacted_screenshots", m.droppedCounts.rejectedUnredactedScreenshots)
                    put("app_log_dropped", m.droppedCounts.appLogDropped)
                },
            )
            put(
                "files",
                buildJsonArray {
                    if (manifestSha256 != null) {
                        add(
                            buildJsonObject {
                                put("path", "manifest.json")
                                put("size_bytes", manifestSizeBytes)
                                put("sha256", manifestSha256)
                                put("category", "manifest")
                            },
                        )
                    }
                    for (entry in m.files) {
                        add(
                            buildJsonObject {
                                put("path", entry.path)
                                put("size_bytes", entry.sizeBytes)
                                put("sha256", entry.sha256)
                                put("category", entry.category)
                            },
                        )
                    }
                },
            )
            put(
                "missing_files",
                buildJsonArray {
                    for (missing in m.missingFiles) {
                        add(
                            buildJsonObject {
                                put("path", missing.path)
                                put("reason", missing.reason)
                                put("error_code", missing.errorCode?.let { JsonPrimitive(it) } ?: JsonNull)
                            },
                        )
                    }
                },
            )
        }
    }
}
