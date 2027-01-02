package com.aliothmoon.maafw.capability

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.calibration.CalibrationCatalog
import com.aliothmoon.maafw.calibration.CalibrationStorage
import com.aliothmoon.maafw.config.passwordPlaintexts
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.diagnostics.HelpIndexDocument
import com.aliothmoon.maafw.diagnostics.HelpIndexRepository
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.SECRET_MASK
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.project.HotfixRuntimeCapabilities
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.RunLogKind
import com.aliothmoon.maafw.runner.RunSessionRecord
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.isBusy
import com.aliothmoon.maafw.telemetry.TelemetryScrubber
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import java.io.File
import java.io.RandomAccessFile
import java.util.Locale

private val readOnlyJson = AppJson.Lenient

/** 仅在 `piRoot/manifest.json` 缺失时的兜底期望模板数，与 `resource/manifest.json` 的 `templates.count` 保持一致。 */
private const val EXPECTED_TEMPLATES_DEFAULT = 51

private data class CapabilityInventoryCounts(
    val readOnlyTools: Int,
    val configWriteTools: Int,
    val virtualDisplayControlTools: Int,
    val resources: Int,
) {
    val totalTools: Int get() = readOnlyTools + configWriteTools + virtualDisplayControlTools
}

/** 优先读取 `piRoot/manifest.json` 的 `mcp` 计数，缺失时从当前 [CapabilityRegistry] 运行时注册表动态派生，避免文档摘要漂移。 */
private fun resolveCapabilityInventoryCounts(platform: CapabilityPlatform): CapabilityInventoryCounts {
    val manifestObj = platform.piRootOrNull()
        ?.let { File(it, "manifest.json") }
        ?.takeIf { it.isFile }
        ?.let { f -> runCatching { readOnlyJson.parseToJsonElement(f.readText(Charsets.UTF_8)).jsonObject }.getOrNull() }
    val mcpObj = manifestObj?.get("mcp") as? JsonObject
    val tiersObj = mcpObj?.get("tiers") as? JsonObject
    val manifestRo = tiersObj?.get("read_only")?.jsonPrimitive?.intOrNull
    val manifestCw = tiersObj?.get("config_write")?.jsonPrimitive?.intOrNull
    val manifestVd = tiersObj?.get("virtual_display_control")?.jsonPrimitive?.intOrNull
    val manifestRes = mcpObj?.get("resources")?.jsonPrimitive?.intOrNull
    if (manifestRo != null && manifestCw != null && manifestVd != null && manifestRes != null) {
        return CapabilityInventoryCounts(
            readOnlyTools = manifestRo,
            configWriteTools = manifestCw,
            virtualDisplayControlTools = manifestVd,
            resources = manifestRes,
        )
    }
    val registry = CapabilityFactory.createRegistry(platform)
    return CapabilityInventoryCounts(
        readOnlyTools = registry.listTools(setOf(PermissionTier.READ_ONLY)).size,
        configWriteTools = registry.listTools(setOf(PermissionTier.CONFIG_WRITE)).size,
        virtualDisplayControlTools = registry.listTools(setOf(PermissionTier.VIRTUAL_DISPLAY_CONTROL)).size,
        resources = registry.listResources().size,
    )
}

internal fun executeReadManual(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val helpIndex = HelpIndexRepository.load(platform.piRootOrNull())
    val sections = loadManualSections(platform, helpIndex)
    val requested = args.optString("section")
    if (requested == null) {
        return CapabilityResult.Success(
            buildJsonObject {
                put("source", if (helpIndex != null) "help_index" else "runtime_fallback")
                put("count", sections.size)
                put(
                    "sections",
                    buildJsonArray {
                        for ((id, title, body) in sections) {
                            add(
                                buildJsonObject {
                                    put("id", id)
                                    put("title", title)
                                    put("length", body.length)
                                },
                            )
                        }
                    },
                )
            },
        )
    }

    // 支持按精确错误码（如 GUARD_TOOL_BROKEN / error/GUARD_TOOL_BROKEN）或任务名（如 PetitFixedFishing / task/PetitFixedFishing）直查
    if (helpIndex != null) {
        val trimmed = requested.trim()
        val errorLookupKey = trimmed.removePrefix("error/").removePrefix("errors/")
        helpIndex.findError(errorLookupKey)?.let { err ->
            val enCopy = err.en
            val body = buildString {
                appendLine("Code: ${err.code} (${err.source} / ${err.severity} / ${err.retryPolicy})")
                if (enCopy.title.isNotBlank()) appendLine("Title: ${enCopy.title}")
                if (enCopy.cause.isNotBlank()) appendLine("Cause: ${enCopy.cause}")
                if (enCopy.hint.isNotBlank()) appendLine("Hint: ${enCopy.hint}")
                appendLine("Action: ${err.actionType}" + if (enCopy.nextActionLabel.isNotBlank()) " (${enCopy.nextActionLabel})" else "")
                if (enCopy.steps.isNotEmpty()) {
                    appendLine("Steps:")
                    enCopy.steps.forEachIndexed { idx, step -> appendLine("${idx + 1}. $step") }
                }
            }.trimEnd()
            return CapabilityResult.Success(
                buildJsonObject {
                    put("section", "error/${err.code}")
                    put("title", "${err.code} ${enCopy.title}".trim())
                    put("content", body)
                },
            )
        }

        val taskLookupKey = trimmed.removePrefix("task/").removePrefix("tasks/")
        helpIndex.findTask(taskLookupKey)?.let { task ->
            val body = buildString {
                appendLine("Task: ${task.name} (${task.label})")
                appendLine("Groups: ${task.groups.joinToString(", ")} | Maturity: ${task.maturity}")
                if (task.description.isNotBlank()) appendLine("Description: ${task.description}")
                val optDetail = task.options.joinToString(", ").ifEmpty { "${task.effectiveOptionCount} configured option(s)" }
                appendLine("Options (${task.effectiveOptionCount}): $optDetail")
            }.trimEnd()
            return CapabilityResult.Success(
                buildJsonObject {
                    put("section", "task/${task.name}")
                    put("title", "${task.name} (${task.label})")
                    put("content", body)
                },
            )
        }
    }

    val needle = requested.lowercase(Locale.ROOT)
    val matched = sections.firstOrNull { it.first.equals(needle, ignoreCase = true) }
        ?: sections.firstOrNull { it.first.lowercase(Locale.ROOT).contains(needle) || it.second.lowercase(Locale.ROOT).contains(needle) }
        ?: return CapabilityResult.Failure(
            code = "section_not_found",
            message = "Manual section '$requested' not found; call read_manual without section to list sections",
        )
    return CapabilityResult.Success(
        buildJsonObject {
            put("section", matched.first)
            put("title", matched.second)
            put("content", matched.third)
        },
    )
}

/**
 * 基于 SSOT `help_index.json`（缺失时安全降级为运行时实时统计）组装结构化手册章节，
 * 彻底移除旧版扫盘不存在的 `docs/` Markdown 文件与过时静态硬编码计数。
 */
private fun loadManualSections(
    platform: CapabilityPlatform,
    helpIndex: HelpIndexDocument? = HelpIndexRepository.load(platform.piRootOrNull()),
): List<Triple<String, String, String>> {
    val counts = resolveCapabilityInventoryCounts(platform)
    val sections = mutableListOf<Triple<String, String, String>>()

    if (helpIndex != null) {
        val c = helpIndex.counts
        sections += Triple(
            "overview",
            "PetitMeow Overview (v${helpIndex.version.ifBlank { platform.appVersion() }})",
            buildString {
                appendLine("Version: ${helpIndex.version.ifBlank { platform.appVersion() }}")
                appendLine("Inventory: ${c.tasks} tasks across ${c.groups} groups, ${c.presets} presets, ${c.options} options, ${c.errors} troubleshooting entries (${c.observabilityErrors} ObservabilityErrorCode).")
                appendLine("MCP capabilities: ${counts.totalTools} tools (${counts.readOnlyTools} READ_ONLY, ${counts.configWriteTools} CONFIG_WRITE, ${counts.virtualDisplayControlTools} VIRTUAL_DISPLAY_CONTROL) + ${counts.resources} read-only resources.")
                appendLine("Control backends: Shizuku (background virtual display), Root (background virtual display), Accessibility (foreground single-finger only). Baseline resolution: 1280x720 with bottom-right UID auto-masking.")
            }.trimEnd(),
        )

        sections += Triple(
            "tasks",
            "Tasks & Groups (${helpIndex.tasks.size} tasks / ${helpIndex.groups.size} groups)",
            buildString {
                val tasksByGroup = helpIndex.tasks.groupBy { it.groups.firstOrNull() ?: "other" }
                for (group in helpIndex.groups) {
                    val items = tasksByGroup[group.name].orEmpty()
                    appendLine("### ${group.name} (${group.label}, ${items.size} tasks)")
                    for (t in items) {
                        val descSuffix = if (t.description.isNotBlank()) " - ${t.description}" else ""
                        appendLine("- ${t.name} [${t.maturity}] (${t.effectiveOptionCount} opts): ${t.label}$descSuffix")
                    }
                }
            }.trimEnd(),
        )

        sections += Triple(
            "presets",
            "Built-in Presets (${helpIndex.presets.size})",
            buildString {
                for (p in helpIndex.presets) {
                    val enabled = p.enabledTasks.joinToString(", ").ifEmpty { "none" }
                    val descSuffix = if (p.description.isNotBlank()) " ${p.description}" else ""
                    appendLine("- ${p.name} (${p.label}): enabled=[$enabled].$descSuffix")
                }
            }.trimEnd(),
        )

        sections += Triple(
            "error-codes",
            "Error Codes & Troubleshooting (${helpIndex.errors.size})",
            buildString {
                appendLine("Query a specific code with read_manual(section=\"<ERROR_CODE>\") for detailed steps.")
                for (err in helpIndex.errors) {
                    val enCopy = err.en
                    val summary = enCopy.title.ifBlank { enCopy.hint }
                    appendLine("- ${err.code} [${err.severity}] (${err.actionType}): $summary")
                }
            }.trimEnd(),
        )
    } else {
        sections += Triple(
            "overview",
            "PetitMeow Mobile Overview",
            "PetitMeow runs Petit Planet automation on Android via MaaFramework and libpetit_agent.so.\n" +
                "Supported control backends: Shizuku (background virtual display), Root (background virtual display), and Accessibility (foreground single-finger only).\n" +
                "Virtual display coordinates are normalized to 1280x720 (MatchHeight scaling) with bottom-right UID auto-masking.",
        )
        sections += Triple(
            "setup-backends",
            "Control Backends & Permissions",
            "- Shizuku (recommended): Starts an isolated MaaFwVirtualDisplay (displayId > 0). Primary Display #0 is never touched unattended.\n" +
                "- Root: Starts the privileged RemoteService via su with the same isolated MaaFwVirtualDisplay.\n" +
                "- Accessibility: Single-finger foreground control via MediaProjection + AccessibilityService. Requires explicit in-app confirmation; multi-touch pinch is rejected.",
        )
    }

    sections += Triple(
        "permission-tiers",
        "Capability Permission Tiers",
        "Total registered capabilities: ${counts.totalTools} tools + ${counts.resources} read-only resources.\n" +
            "- READ_ONLY (${counts.readOnlyTools} tools + ${counts.resources} resources): Status, task catalog, logs, backups, anchors, runtime health, diagnostic bundle export, island maps, resource inspection, and blueprint read/diff.\n" +
            "- CONFIG_WRITE (${counts.configWriteTools} tools): Task toggles/order/options, atomic batch (up to 50 ops), 20-slot backup & restore, session overrides (max 64), runtime reload, anchor/map overrides, redeem codes, resource management, and blueprint editing.\n" +
            "- VIRTUAL_DISPLAY_CONTROL (${counts.virtualDisplayControlTools} tools): Virtual display lifecycle, screen capture (UID masked by default), camera/joystick/click/swipe/hold/pinch/text input, task/blueprint execution, offline C++ probe, and offline PP-OCRv6.",
    )
    sections += Triple(
        "calibration-guide",
        "Calibration Anchors & Safe Zones",
        "Base reference: 1280x720, MatchHeight scaling, 9-grid anchors (top_left..bottom_right).\n" +
            "- Total point slots: ${CalibrationCatalog.pointSlots.size} (${CalibrationCatalog.pointSlots.joinToString { it.key }})\n" +
            "- Total ROI slots: ${CalibrationCatalog.roiSlots.size}\n" +
            "- Custom overrides are stored under <piRoot>/overrides/profiles/<w>x<h>.json and templates under <piRoot>/overrides/images/.",
    )
    if (helpIndex == null) {
        sections += Triple(
            "troubleshooting",
            "Safety & Troubleshooting",
            "- Registered ObservabilityErrorCode catalog entries: ${ObservabilityErrorCode.catalog.size}.\n" +
                "- If virtual display touch fails, call get_virtual_display_status and ensure display_id > 0.\n" +
                "- Run verify_runtime_health to confirm libpetit_agent.so, libMaaFramework.so, template inventory, and ONNX SHA-256 digests.\n" +
                "- All log outputs and OCR hits are filtered for bottom-right UID and scrubbed with TelemetryScrubber.",
        )
    }
    return sections
}

internal fun buildFullManualMarkdown(platform: CapabilityPlatform): String =
    loadManualSections(platform).joinToString("\n\n") { (id, title, body) ->
        if (body.startsWith("##")) body else "## $title ($id)\n\n$body"
    }

internal suspend fun executeReadRecentLogs(platform: CapabilityPlatform, args: JsonObject): CapabilityResult =
    withContext(Dispatchers.IO) {
        val source = (args.optString("source") ?: "all").lowercase(Locale.ROOT)
        require(source in setOf("messages", "errors", "ocr", "all")) {
            "Invalid source '$source'; expected messages|errors|ocr|all"
        }
        val limit = (args.optInt("limit", 30) ?: 30).coerceIn(1, 100)
        val keyword = args.optString("keyword")?.lowercase(Locale.ROOT)
        val tailKb = (args.optInt("tail_kb", 64) ?: 64).coerceIn(4, 512)

        val cfg = runCatching { platform.configurationStore.data.first() }.getOrDefault(UserConfiguration())
        val secrets = cfg.passwordPlaintexts()

        val rawLines = mutableListOf<String>()
        for (entry in platform.recentRunLogLines(500)) {
            val include = when (source) {
                "errors" -> entry.kind == RunLogKind.Error || entry.kind == RunLogKind.Warning || entry.kind == RunLogKind.AgentError
                "ocr" -> entry.text.contains("ocr", ignoreCase = true)
                "messages" -> entry.kind != RunLogKind.Verbose
                else -> true
            }
            if (include) {
                rawLines += "[${entry.kind.name.uppercase(Locale.ROOT)}] ${entry.text}"
            }
        }

        // 仅当内存缓冲为空时才回退读取最新会话 .jsonl，避免同一轮日志在内存与磁盘文件中被重复拼接两遍
        if (rawLines.isEmpty()) {
            val latestSession = runCatching { platform.sessionLogStore?.list()?.firstOrNull() }.getOrNull()
            if (latestSession != null) {
                val records = runCatching { platform.sessionLogStore?.read(latestSession.fileName).orEmpty() }.getOrDefault(emptyList())
                for (rec in records) {
                    if (rec is RunSessionRecord.Line) {
                        val include = when (source) {
                            "errors" -> rec.kind == RunLogKind.Error || rec.kind == RunLogKind.Warning || rec.kind == RunLogKind.AgentError
                            "ocr" -> rec.text.contains("ocr", ignoreCase = true)
                            "messages" -> rec.kind != RunLogKind.Verbose
                            else -> true
                        }
                        if (include) rawLines += "[${rec.kind.name.uppercase(Locale.ROOT)}] ${rec.text}"
                    }
                }
            }
        }

        if (source == "ocr" || source == "errors" || (source == "all" && rawLines.size < limit)) {
            val logDir = File(platform.appFilesRoot(), AppFiles.LOG_DIR)
            val fileCandidates = listOf(File(logDir, "maa.log"), File(logDir, "maafw.log"), File(logDir, "app.log"))
            for (logFile in fileCandidates) {
                if (!logFile.isFile) continue
                for (line in readFileTailLines(logFile, tailKb * 1024)) {
                    val include = when (source) {
                        "errors" -> line.contains("ERR", ignoreCase = true) || line.contains("WARN", ignoreCase = true) || line.contains("FAIL", ignoreCase = true)
                        "ocr" -> line.contains("ocr", ignoreCase = true)
                        else -> true
                    }
                    if (include) rawLines += line
                }
            }
        }

        val deduped = ArrayList<String>(limit)
        var lastLine: String? = null
        for (raw in rawLines) {
            val scrubbed = TelemetryScrubber.scrubText(raw.trim(), secrets)
            if (scrubbed.isEmpty()) continue
            if (keyword != null && !scrubbed.lowercase(Locale.ROOT).contains(keyword)) continue
            if (scrubbed == lastLine) continue
            lastLine = scrubbed
            deduped += scrubbed
        }
        val tail = deduped.takeLast(limit)

        CapabilityResult.Success(
            buildJsonObject {
                put("source", source)
                put("count", tail.size)
                put("lines", buildJsonArray { tail.forEach { add(JsonPrimitive(it)) } })
            },
        )
    }

private fun readFileTailLines(file: File, maxBytes: Int): List<String> = runCatching {
    RandomAccessFile(file, "r").use { raf ->
        val len = raf.length()
        val toRead = minOf(len, maxBytes.toLong()).toInt()
        if (toRead <= 0) return emptyList()
        raf.seek(len - toRead)
        val buf = ByteArray(toRead)
        raf.readFully(buf)
        buf.toString(Charsets.UTF_8).lineSequence().filter { it.isNotBlank() }.toList()
    }
}.getOrDefault(emptyList())

internal suspend fun executeListErrorSnapshots(platform: CapabilityPlatform, args: JsonObject): CapabilityResult =
    withContext(Dispatchers.IO) {
        val folder = (args.optString("folder") ?: "both").lowercase(Locale.ROOT)
        require(folder in setOf("both", "on_error", "mcp_captures")) {
            "Invalid folder '$folder'; expected both|on_error|mcp_captures"
        }
        val limit = (args.optInt("limit", 15) ?: 15).coerceIn(1, 50)
        val root = platform.appFilesRoot()
        val targets = buildList {
            if (folder == "both" || folder == "on_error") {
                add("on_error" to File(File(root, AppFiles.LOG_DIR), "on_error"))
            }
            if (folder == "both" || folder == "mcp_captures") {
                add("mcp_captures" to File(root, MCP_CAPTURES_DIR_NAME))
            }
        }

        data class SnapItem(val folder: String, val relPath: String, val file: File)
        val found = mutableListOf<SnapItem>()
        for ((tag, dir) in targets) {
            if (!dir.isDirectory) continue
            val dirCanon = runCatching { dir.canonicalFile }.getOrDefault(dir)
            dirCanon.walkTopDown()
                .maxDepth(3)
                .filter { it.isFile && !it.name.startsWith(".raw_") && it.extension.lowercase(Locale.ROOT) in IMAGE_EXTS }
                .forEach { f ->
                    val rel = f.relativeTo(dirCanon).path.replace('\\', '/')
                    found += SnapItem(tag, "$tag/$rel", f)
                }
        }

        val sorted = found.sortedByDescending { it.file.lastModified() }.take(limit)
        CapabilityResult.Success(
            buildJsonObject {
                put("folder", folder)
                put("count", sorted.size)
                put(
                    "snapshots",
                    buildJsonArray {
                        for (item in sorted) {
                            add(
                                buildJsonObject {
                                    put("name", item.file.name)
                                    put("rel_path", item.relPath)
                                    put("folder", item.folder)
                                    put("size_bytes", item.file.length())
                                    put("modified_at", item.file.lastModified())
                                },
                            )
                        }
                    },
                )
            },
        )
    }

internal suspend fun executeVerifyRuntimeHealth(platform: CapabilityPlatform): JsonObject =
    withContext(Dispatchers.IO) {
        val piRoot = platform.piRootOrNull()
        val agentReady = platform.probeBridge.isAvailable()
        val inprocAgentReady = platform.probeBridge.isInProcAvailable()
        val maafwReady = platform.isMaaFrameworkLoaded()
        val info = platform.deviceInfo()
        val telemetryOff = !info.telemetryEnabled

        val manifestFile = piRoot?.let { File(it, "manifest.json") }?.takeIf { it.isFile }
        val manifestObj = manifestFile?.let { f ->
            runCatching { readOnlyJson.parseToJsonElement(f.readText(Charsets.UTF_8)).jsonObject }.getOrNull()
        }

        val imageDir = piRoot?.let { File(it, "resource/image") }
        val actualTemplates = if (imageDir != null && imageDir.isDirectory) {
            imageDir.walkTopDown().count { it.isFile && it.extension.lowercase(Locale.ROOT) == "png" }
        } else {
            0
        }
        val expectedTemplates = manifestObj?.get("templates")?.jsonObject?.get("count")?.jsonPrimitive?.intOrNull
            ?: EXPECTED_TEMPLATES_DEFAULT
        val missingTemplates = (expectedTemplates - actualTemplates).coerceAtLeast(0)

        val overrideDir = piRoot?.let { CalibrationStorage.imagesDir(it) }
        val overrideTemplates = if (overrideDir != null && overrideDir.isDirectory) {
            overrideDir.walkTopDown().count { it.isFile && it.extension.lowercase(Locale.ROOT) == "png" }
        } else {
            0
        }

        var modelsShaOk = true
        val modelChecks = mutableListOf<JsonObject>()
        val manifestModels = manifestObj?.get("models")?.jsonArray
        if (piRoot != null && manifestModels != null) {
            for (el in manifestModels) {
                val m = el as? JsonObject ?: continue
                val rel = m["path"]?.jsonPrimitive?.content ?: continue
                val expectedHash = m["sha256"]?.jsonPrimitive?.content?.lowercase(Locale.ROOT) ?: ""
                val required = m["required"]?.jsonPrimitive?.content?.toBooleanStrictOrNull() ?: true
                val file = File(piRoot, rel)
                val exists = file.isFile
                val actualHash = if (exists && expectedHash.isNotEmpty()) sha256Hex(file) else ""
                val ok = if (exists) (expectedHash.isEmpty() || actualHash == expectedHash) else !required
                if (!ok) modelsShaOk = false
                modelChecks += buildJsonObject {
                    put("path", rel)
                    put("required", required)
                    put("exists", exists)
                    put("sha256_ok", ok)
                }
            }
        } else if (piRoot != null) {
            val requiredModels = listOf(
                "resource/model/ocr/det.onnx",
                "resource/model/ocr/rec.onnx",
                "resource/model/ocr/keys.txt",
            )
            modelsShaOk = requiredModels.all { File(piRoot, it).isFile }
        } else {
            modelsShaOk = false
        }

        val interfaceOk = piRoot != null && File(piRoot, "interface.json").isFile
        val healthy = agentReady && maafwReady && interfaceOk && missingTemplates == 0 && modelsShaOk && telemetryOff

        buildJsonObject {
            put("healthy", healthy)
            put("agent_so_ready", agentReady)
            put("inproc_agent_so_ready", inprocAgentReady)
            put("maafw_ready", maafwReady)
            put("interface_ready", interfaceOk)
            put(
                "templates",
                buildJsonObject {
                    put("total", actualTemplates)
                    put("expected", expectedTemplates)
                    put("missing", missingTemplates)
                    put("overrides", overrideTemplates)
                },
            )
            put("models_sha256_ok", modelsShaOk)
            put("models", JsonArray(modelChecks))
            put("telemetry_off", telemetryOff)
            put("actions_count", HotfixRuntimeCapabilities.DEFAULT_SUPPORTED_CUSTOM_ACTIONS.size)
        }
    }

internal suspend fun executeGetTaskStatus(platform: CapabilityPlatform, args: JsonObject): CapabilityResult {
    val logLimit = (args.optInt("log_limit", 10) ?: 10).coerceIn(0, 100)
    val state = platform.runnerPort.state.value
    val active = state.activeExecution
    val startedAt = platform.executionTracker.activeStartedAtMs
    val elapsedMs = if (state.phase.isBusy && startedAt != null) {
        (System.currentTimeMillis() - startedAt).coerceAtLeast(0L)
    } else {
        0L
    }
    val cfg = runCatching { platform.configurationStore.data.first() }.getOrDefault(UserConfiguration())
    val secrets = cfg.passwordPlaintexts()
    val recentLogs = if (logLimit == 0) {
        emptyList()
    } else {
        platform.recentRunLogLines(logLimit).map {
            TelemetryScrubber.scrubText("[${it.kind.name.uppercase(Locale.ROOT)}] ${it.text}", secrets)
        }
    }

    return CapabilityResult.Success(
        buildJsonObject {
            put("phase", phaseName(state.phase))
            put("busy", state.phase.isBusy)
            put(
                "active_execution",
                if (active != null) {
                    buildJsonObject {
                        put("execution_id", active.executionId)
                        put("configuration_id", active.runConfigurationId.value)
                        put("current_task", active.currentTaskName ?: "")
                        put("current_task_label", active.currentTaskLabel ?: "")
                        put("completed_tasks", active.completedTaskCount)
                        put("total_tasks", active.totalTaskCount)
                    }
                } else {
                    JsonNull
                },
            )
            put("latest_result", state.latestResult?.let(::executionResultName) ?: "")
            put("elapsed_ms", elapsedMs)
            put(
                "history",
                buildJsonArray {
                    for (h in platform.executionTracker.snapshotHistory(15)) {
                        add(
                            buildJsonObject {
                                put("execution_id", h.executionId)
                                put("label", h.label)
                                put("tasks", buildJsonArray { h.tasks.forEach { add(JsonPrimitive(it)) } })
                                put("started_at_ms", h.startedAtMs)
                                if (h.endedAtMs != null) put("ended_at_ms", h.endedAtMs)
                                put("status", h.status)
                                if (!h.message.isNullOrBlank()) {
                                    put("message", TelemetryScrubber.scrubText(h.message, secrets))
                                }
                            },
                        )
                    }
                },
            )
            put("recent_logs", buildJsonArray { recentLogs.forEach { add(JsonPrimitive(it)) } })
        },
    )
}

internal fun buildDeviceInfoJson(platform: CapabilityPlatform): JsonObject {
    val info = platform.deviceInfo()
    return buildJsonObject {
        put("device", info.device)
        put("api_level", info.apiLevel)
        put("app_version", info.appVersion)
        put(
            "screen",
            buildJsonObject {
                put("width", info.screenWidth)
                put("height", info.screenHeight)
            },
        )
        put(
            "safe_insets",
            buildJsonObject {
                put("left", info.safeInsets.left)
                put("top", info.safeInsets.top)
                put("right", info.safeInsets.right)
                put("bottom", info.safeInsets.bottom)
            },
        )
        put("backend", info.backend.name.lowercase(Locale.ROOT))
        put("backend_granted", info.backendGranted)
        put("service_connected", info.serviceConnected)
        put("run_mode", info.runMode.name.lowercase(Locale.ROOT))
        put("foreground_debug_allowed", info.foregroundDebugAllowed)
        put(
            "battery",
            buildJsonObject {
                put("pct", info.batteryPct)
                put("charging", info.batteryCharging)
            },
        )
        put("fgs_active", info.fgsActive)
    }
}

internal fun buildTemplatesInventoryJson(platform: CapabilityPlatform): JsonObject {
    val piRoot = platform.piRootOrNull()
    val builtinDir = piRoot?.let { File(it, "resource/image") }
    val overrideDir = piRoot?.let { CalibrationStorage.imagesDir(it) }

    val builtinMap = collectPngFiles(builtinDir)
    val overrideMap = collectPngFiles(overrideDir)
    val allKeys = (builtinMap.keys + overrideMap.keys).sorted()

    return buildJsonObject {
        put("builtin_count", builtinMap.size)
        put("override_count", overrideMap.size)
        put("total_unique", allKeys.size)
        put(
            "templates",
            buildJsonArray {
                for (rel in allKeys) {
                    val b = builtinMap[rel]
                    val o = overrideMap[rel]
                    add(
                        buildJsonObject {
                            put("rel_path", rel)
                            put("has_builtin", b != null)
                            put("has_override", o != null)
                            if (b != null) put("builtin_bytes", b.length())
                            if (o != null) put("override_bytes", o.length())
                        },
                    )
                }
            },
        )
    }
}

private fun collectPngFiles(dir: File?): Map<String, File> {
    if (dir == null || !dir.isDirectory) return emptyMap()
    val root = runCatching { dir.canonicalFile }.getOrDefault(dir)
    val out = LinkedHashMap<String, File>()
    root.walkTopDown()
        .filter { it.isFile && it.extension.lowercase(Locale.ROOT) == "png" }
        .forEach { f ->
            out[f.relativeTo(root).path.replace('\\', '/')] = f
        }
    return out
}

internal fun phaseName(phase: RunnerPhase): String = when (phase) {
    is RunnerPhase.Unavailable -> "unavailable"
    RunnerPhase.Idle -> "idle"
    RunnerPhase.Preparing -> "preparing"
    RunnerPhase.Running -> "running"
    RunnerPhase.Stopping -> "stopping"
}

internal fun executionResultName(result: ExecutionResult): String = when (result) {
    is ExecutionResult.Completed -> "completed"
    is ExecutionResult.CompletedWithFailures -> "completed_with_failures"
    is ExecutionResult.Cancelled -> "cancelled"
    is ExecutionResult.Failed -> "failed"
}

internal fun findPageOrThrow(config: UserConfiguration, pageRef: String): RunConfiguration {
    val key = pageRef.trim()
    require(key.isNotEmpty()) { "page must not be blank" }
    config.configurations.firstOrNull { it.id.value == key }?.let { return it }
    val byName = config.configurations.filter { it.name == key }
    if (byName.size == 1) return byName.first()
    if (byName.size > 1) {
        throw IllegalArgumentException("Ambiguous page name '$key'; specify configuration id instead")
    }
    throw IllegalArgumentException("Configuration page '$key' not found")
}

internal fun findConfiguredTaskOrThrow(
    page: RunConfiguration,
    taskName: String,
    taskId: String?,
): com.aliothmoon.maafw.domain.ConfiguredTask {
    if (!taskId.isNullOrBlank()) {
        val byId = page.tasks.firstOrNull { it.instanceId == taskId }
            ?: throw IllegalArgumentException("Task instance '$taskId' not found on page '${page.name}'")
        require(byId.taskName == taskName) {
            "Task instance '$taskId' belongs to '${byId.taskName}', not '$taskName'"
        }
        return byId
    }
    val matches = page.tasks.filter { it.taskName == taskName }
    if (matches.isEmpty()) {
        throw IllegalArgumentException("Task '$taskName' not found on page '${page.name}'")
    }
    if (matches.size > 1) {
        throw IllegalArgumentException(
            "Multiple instances of task '$taskName' found on page '${page.name}'; specify task_id",
        )
    }
    return matches.first()
}

private val IMAGE_EXTS = setOf("png", "jpg", "jpeg", "webp")
