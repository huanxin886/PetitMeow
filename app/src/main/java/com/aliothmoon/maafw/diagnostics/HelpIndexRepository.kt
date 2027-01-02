package com.aliothmoon.maafw.diagnostics

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber
import java.io.File
import java.util.Locale

@Serializable
data class HelpIndexCounts(
    val tasks: Int = 0,
    val groups: Int = 0,
    val presets: Int = 0,
    val options: Int = 0,
    val errors: Int = 0,
    @SerialName("observability_errors")
    val observabilityErrors: Int = 0,
    @SerialName("mcp_tools")
    val mcpTools: Int = 0,
    @SerialName("mcp_resources")
    val mcpResources: Int = 0,
)

@Serializable
data class HelpGroupSummary(
    val name: String,
    val label: String = "",
    val description: String = "",
    @SerialName("task_count")
    val taskCount: Int = 0,
)

@Serializable
data class HelpTaskSummary(
    val name: String,
    val label: String = "",
    val description: String = "",
    val groups: List<String> = emptyList(),
    val maturity: String = "stable",
    @SerialName("option_count")
    val optionCount: Int = 0,
    val options: List<String> = emptyList(),
    val docSlug: String = "reference",
) {
    val effectiveOptionCount: Int get() = if (optionCount > 0) optionCount else options.size
}

@Serializable
data class HelpPresetSummary(
    val name: String,
    val label: String = "",
    val description: String = "",
    val tasks: List<String> = emptyList(),
    @SerialName("enabled_tasks")
    val enabledTasks: List<String> = emptyList(),
    val docSlug: String = "reference",
)

@Serializable
data class HelpErrorLocaleCopy(
    val title: String = "",
    val hint: String = "",
    val nextActionLabel: String = "",
    val cause: String = "",
    val steps: List<String> = emptyList(),
)

@Serializable
data class HelpErrorEntry(
    val code: String,
    val domain: String = "",
    val source: String = "",
    val severity: String = "error",
    val stage: String = "",
    val module: String = "",
    val retryPolicy: String = "",
    val userHintKey: String = "",
    val nextActionKey: String = "",
    val actionType: String = "NONE",
    val actionTarget: String = "",
    val docSlug: String = ObsErrorStrings.DEFAULT_DOC_SLUG,
    val zh: HelpErrorLocaleCopy = HelpErrorLocaleCopy(),
    val en: HelpErrorLocaleCopy = HelpErrorLocaleCopy(),
) {
    fun localized(isEnglish: Boolean): HelpErrorLocaleCopy = if (isEnglish) en else zh

    fun resolvedAction(): DiagnosticAction =
        DiagnosticAction.entries.firstOrNull { it.name == actionType }
            ?: ObsErrorStrings.actionForErrorCode(code)
}

@Serializable
data class HelpIndexDocument(
    @SerialName("schema_version")
    val schemaVersion: Int = 1,
    val version: String = "",
    val counts: HelpIndexCounts = HelpIndexCounts(),
    val groups: List<HelpGroupSummary> = emptyList(),
    val tasks: List<HelpTaskSummary> = emptyList(),
    val presets: List<HelpPresetSummary> = emptyList(),
    val errors: List<HelpErrorEntry> = emptyList(),
) {
    private val errorsByCode: Map<String, HelpErrorEntry> by lazy(LazyThreadSafetyMode.PUBLICATION) {
        errors.associateBy { it.code.uppercase(Locale.ROOT) }
    }

    private val tasksByName: Map<String, HelpTaskSummary> by lazy(LazyThreadSafetyMode.PUBLICATION) {
        tasks.associateBy { it.name.lowercase(Locale.ROOT) }
    }

    fun findError(code: String?): HelpErrorEntry? {
        val key = code?.trim()?.takeIf(String::isNotEmpty)?.uppercase(Locale.ROOT) ?: return null
        return errorsByCode[key]
    }

    fun findTask(taskName: String?): HelpTaskSummary? {
        val key = taskName?.trim()?.takeIf(String::isNotEmpty)?.lowercase(Locale.ROOT) ?: return null
        return tasksByName[key]
    }
}

/**
 * 离线排障与帮助索引只读仓库：从 `<piRoot>/resource/data/help_index.json` 读取并按文件签名缓存。
 *
 * 复用项目既有 [AppJson.Lenient]（kotlinx.serialization），零新增三方依赖；
 * 文件缺失或损坏时记录警告并返回 null，由调用方安全回退至强类型 `ObsErrorStrings` 静态映射。
 */
object HelpIndexRepository {

    const val RELATIVE_PATH: String = "resource/data/help_index.json"

    private data class CacheKey(
        val path: String,
        val lastModified: Long,
        val length: Long,
    )

    private data class CachedEntry(
        val key: CacheKey,
        val document: HelpIndexDocument,
    )

    private val lock = Any()

    @Volatile
    private var cached: CachedEntry? = null

    fun resolveFile(piRoot: File?): File? = piRoot?.let { File(it, RELATIVE_PATH) }

    fun load(piRoot: File?): HelpIndexDocument? {
        val file = resolveFile(piRoot) ?: return null
        if (!file.isFile) return null
        val key = CacheKey(
            path = file.absolutePath,
            lastModified = file.lastModified(),
            length = file.length(),
        )
        cached?.takeIf { it.key == key }?.let { return it.document }

        synchronized(lock) {
            cached?.takeIf { it.key == key }?.let { return it.document }
            val parsed = parseFile(file) ?: return null
            cached = CachedEntry(key = key, document = parsed)
            return parsed
        }
    }

    fun findError(piRoot: File?, code: String?): HelpErrorEntry? =
        load(piRoot)?.findError(code)

    internal fun clearCacheForTest() {
        synchronized(lock) {
            cached = null
        }
    }

    private fun parseFile(file: File): HelpIndexDocument? {
        return try {
            val raw = file.readText(Charsets.UTF_8)
            AppJson.Lenient.decodeFromString(HelpIndexDocument.serializer(), raw)
        } catch (e: Exception) {
            Timber.w(e, "Failed to parse offline help index: %s", file.path)
            null
        }
    }
}
