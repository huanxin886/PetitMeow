package com.aliothmoon.maafw.capability

import com.aliothmoon.maafw.project.PiUnpackGeneration
import com.aliothmoon.maafw.project.ResourceFileManager
import com.aliothmoon.maafw.runner.isBusy
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

private const val DEFAULT_SAMPLE_LIMIT = 30
private const val MAX_SAMPLE_LIMIT = 200

/**
 * 资源文件管理 MCP / Capability 工具集（供 `CapabilityFactory.createRegistry` 注册）：
 * - `inspect_resources`（`READ_ONLY`）：返回内置清单 vs 磁盘现状体检报告；
 * - `manage_resources`（`CONFIG_WRITE`，校验空闲态）：执行同步内置/补齐缺失/清理旧资源并刷新仓库与 OCR 缓存。
 */
fun buildResourceManagementTools(platform: CapabilityPlatform): List<CapabilityTool> = listOf(
    CapabilityTool(
        name = "inspect_resources",
        description = "Inspect installed PI resources against the bundled manifest: report source (bundled/custom/not_installed), file/byte counts, missing, outdated/modified, obsolete files, stale temp entries, and whether a newer bundled update is available for a custom pack.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.READ_ONLY,
        inputSchema = schemaObject(
            properties = mapOf(
                "verify_hashes" to propBool("When true (default), verify SHA-256 hashes of all bundled files on disk; when false, check existence and size only."),
                "sample_limit" to propInt("Maximum sample paths returned per issue category (default 30, range 1..200).", min = 1, max = MAX_SAMPLE_LIMIT),
            ),
        ),
        execute = { _, args ->
            withContext(Dispatchers.IO) {
                catchingArgs { executeInspectResources(platform, args) }
            }
        },
    ),
    CapabilityTool(
        name = "manage_resources",
        description = "Maintain installed PI resources while idle (never deletes or overwrites overrides/): sync_bundled replaces missing/changed bundled files and deletes obsolete files/temps; merge_missing fills only missing bundled files while preserving custom edits; cleanup_obsolete removes obsolete files, stale temp dirs, empty dirs, and expired logs. Reloads ProjectRepository and invalidates OfflineOcrEngine cache.",
        category = ToolCategory.CONFIG_AND_ASSETS,
        tier = PermissionTier.CONFIG_WRITE,
        inputSchema = schemaObject(
            properties = mapOf(
                "action" to propString(
                    "Maintenance action to run.",
                    enumValues = listOf(
                        ResourceFileManager.ACTION_SYNC_BUNDLED,
                        ResourceFileManager.ACTION_MERGE_MISSING,
                        ResourceFileManager.ACTION_CLEANUP_OBSOLETE,
                    ),
                ),
                "force_all" to propBool("Only for action=sync_bundled: rewrite all bundled files instead of skipping SHA-256-unchanged files (default false)."),
            ),
            required = listOf("action"),
        ),
        execute = { _, args ->
            catchingArgs { executeManageResources(platform, args) }
        },
    ),
)

private fun executeInspectResources(
    platform: CapabilityPlatform,
    args: JsonObject,
): CapabilityResult {
    val manager = platform.resourceFileManagerOrNull()
        ?: return CapabilityResult.Failure(
            code = "resource_manager_unavailable",
            message = "ResourceFileManager is not wired on this platform",
        )
    val verifyHashes = args.optBool("verify_hashes", default = true)
    val sampleLimit = (args.optInt("sample_limit", default = DEFAULT_SAMPLE_LIMIT) ?: DEFAULT_SAMPLE_LIMIT)
        .coerceIn(1, MAX_SAMPLE_LIMIT)

    val report = manager.inspect(verifyHashes = verifyHashes)
    return CapabilityResult.Success(
        buildJsonObject {
            put("source", report.source.wire)
            put("pi_root", report.piRootPath)
            put("bundled_manifest_sha256", report.bundledManifestSha256)
            put(
                "installed_manifest_sha256",
                report.installedManifestSha256?.let(::JsonPrimitive) ?: JsonNull,
            )
            put(
                "custom_base_manifest_sha256",
                report.customBaseManifestSha256?.let(::JsonPrimitive) ?: JsonNull,
            )
            put("is_healthy_bundled", report.isHealthyBundled)
            put("has_actionable_issues", report.hasActionableIssues)
            put("has_bundled_update_for_custom", report.hasBundledUpdateForCustom)
            put(
                "counts",
                buildJsonObject {
                    put("bundled_files", report.bundledFileCount)
                    put("disk_managed_files", report.diskManagedFileCount)
                    put("matched_files", report.matchedFileCount)
                    put("missing_files", report.missingFiles.size)
                    put("outdated_or_modified_files", report.outdatedOrModifiedFiles.size)
                    put("obsolete_files", report.obsoleteFiles.size)
                    put("stale_temp_entries", report.staleTempEntries.size)
                },
            )
            put(
                "bytes",
                buildJsonObject {
                    put("bundled_total", report.bundledTotalBytes)
                    put("disk_managed_total", report.diskManagedTotalBytes)
                },
            )
            put(
                "protected_entries_present",
                buildJsonArray { report.protectedEntriesPresent.forEach { add(JsonPrimitive(it)) } },
            )
            put(
                "samples",
                buildJsonObject {
                    put("limit", sampleLimit)
                    put(
                        "missing_files",
                        buildJsonArray { report.missingFiles.take(sampleLimit).forEach { add(JsonPrimitive(it)) } },
                    )
                    put(
                        "outdated_or_modified_files",
                        buildJsonArray {
                            report.outdatedOrModifiedFiles.take(sampleLimit).forEach { add(JsonPrimitive(it)) }
                        },
                    )
                    put(
                        "obsolete_files",
                        buildJsonArray { report.obsoleteFiles.take(sampleLimit).forEach { add(JsonPrimitive(it)) } },
                    )
                    put(
                        "stale_temp_entries",
                        buildJsonArray {
                            report.staleTempEntries.take(sampleLimit).forEach { add(JsonPrimitive(it)) }
                        },
                    )
                },
            )
        },
    )
}

private suspend fun executeManageResources(
    platform: CapabilityPlatform,
    args: JsonObject,
): CapabilityResult {
    if (platform.runnerPort.state.value.phase.isBusy) {
        return CapabilityResult.Failure(
            code = "runner_busy",
            message = "Stop the running task before calling manage_resources",
            retryable = true,
        )
    }
    val action = args.reqString("action")
    val forceAll = args.optBool("force_all", default = false)
    require(
        action == ResourceFileManager.ACTION_SYNC_BUNDLED ||
            action == ResourceFileManager.ACTION_MERGE_MISSING ||
            action == ResourceFileManager.ACTION_CLEANUP_OBSOLETE,
    ) {
        "Unsupported action '$action'; expected sync_bundled, merge_missing, or cleanup_obsolete"
    }

    val manager = platform.resourceFileManagerOrNull()
        ?: return CapabilityResult.Failure(
            code = "resource_manager_unavailable",
            message = "ResourceFileManager is not wired on this platform",
        )

    val result = withContext(Dispatchers.IO) {
        when (action) {
            ResourceFileManager.ACTION_SYNC_BUNDLED -> manager.syncBundled(forceAll = forceAll)
            ResourceFileManager.ACTION_MERGE_MISSING -> manager.mergeBundledMissing()
            ResourceFileManager.ACTION_CLEANUP_OBSOLETE -> manager.cleanupObsolete()
            else -> error("Unreachable action: $action")
        }
    }

    PiUnpackGeneration.bump()
    platform.projectRepository.reload()
    platform.ocrEngine.invalidate()

    return CapabilityResult.Success(
        buildJsonObject {
            put("action", result.action)
            put("source_after", result.sourceAfter.wire)
            put("written_files", result.writtenFiles)
            put("skipped_unchanged_files", result.skippedUnchangedFiles)
            put("deleted_obsolete_files", result.deletedObsoleteFiles)
            put("deleted_temp_entries", result.deletedTempEntries)
            put("pruned_empty_dirs", result.prunedEmptyDirs)
            put("pruned_stale_logs", result.prunedStaleLogs)
            put("freed_bytes", result.freedBytes)
            put("bundled_manifest_sha256", result.bundledManifestSha256)
            put("project_reloaded", true)
            put("ocr_cache_invalidated", true)
        },
    )
}
