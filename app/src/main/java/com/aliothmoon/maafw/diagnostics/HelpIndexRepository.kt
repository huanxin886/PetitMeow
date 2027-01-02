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
    val workbenches: Int = 0,
    @SerialName("help_scenes")
    val helpScenes: Int = 0,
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
data class WorkbenchHelpLocaleCopy(
    val title: String = "",
    val summary: String = "",
    val steps: List<String> = emptyList(),
    val pitfalls: List<String> = emptyList(),
)

@Serializable
data class WorkbenchHelpEntry(
    val id: String,
    val docSlug: String = HelpIndexRepository.DEFAULT_HELP_SLUG,
    val docAnchor: String = "",
    val zh: WorkbenchHelpLocaleCopy = WorkbenchHelpLocaleCopy(),
    val en: WorkbenchHelpLocaleCopy = WorkbenchHelpLocaleCopy(),
) {
    fun localized(isEnglish: Boolean): WorkbenchHelpLocaleCopy = if (isEnglish) en else zh

    fun officialDocUrl(isEnglish: Boolean): String =
        HelpIndexRepository.buildOfficialDocUrl(docSlug = docSlug, docAnchor = docAnchor, isEnglish = isEnglish)
}

@Serializable
data class HelpSceneLocaleCopy(
    val title: String = "",
    val summary: String = "",
    val steps: List<String> = emptyList(),
    val tips: List<String> = emptyList(),
)

@Serializable
data class HelpSceneEntry(
    val id: String,
    val docSlug: String = HelpIndexRepository.DEFAULT_HELP_SLUG,
    val actionType: String = "NONE",
    val zh: HelpSceneLocaleCopy = HelpSceneLocaleCopy(),
    val en: HelpSceneLocaleCopy = HelpSceneLocaleCopy(),
) {
    fun localized(isEnglish: Boolean): HelpSceneLocaleCopy = if (isEnglish) en else zh

    fun officialDocUrl(isEnglish: Boolean): String =
        HelpIndexRepository.buildOfficialDocUrl(docSlug = docSlug, docAnchor = "", isEnglish = isEnglish)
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
    val workbenches: List<WorkbenchHelpEntry> = emptyList(),
    @SerialName("help_scenes")
    val helpScenes: List<HelpSceneEntry> = emptyList(),
) {
    private val errorsByCode: Map<String, HelpErrorEntry> by lazy(LazyThreadSafetyMode.PUBLICATION) {
        errors.associateBy { it.code.uppercase(Locale.ROOT) }
    }

    private val tasksByName: Map<String, HelpTaskSummary> by lazy(LazyThreadSafetyMode.PUBLICATION) {
        tasks.associateBy { it.name.lowercase(Locale.ROOT) }
    }

    private val workbenchesById: Map<String, WorkbenchHelpEntry> by lazy(LazyThreadSafetyMode.PUBLICATION) {
        workbenches.associateBy { it.id.lowercase(Locale.ROOT) }
    }

    private val helpScenesById: Map<String, HelpSceneEntry> by lazy(LazyThreadSafetyMode.PUBLICATION) {
        helpScenes.associateBy { it.id.lowercase(Locale.ROOT) }
    }

    fun findError(code: String?): HelpErrorEntry? {
        val key = code?.trim()?.takeIf(String::isNotEmpty)?.uppercase(Locale.ROOT) ?: return null
        return errorsByCode[key]
    }

    fun findTask(taskName: String?): HelpTaskSummary? {
        val key = taskName?.trim()?.takeIf(String::isNotEmpty)?.lowercase(Locale.ROOT) ?: return null
        return tasksByName[key]
    }

    fun findWorkbench(id: String?): WorkbenchHelpEntry? {
        val key = id?.trim()?.takeIf(String::isNotEmpty)?.lowercase(Locale.ROOT) ?: return null
        return workbenchesById[key]
    }

    fun listWorkbenches(): List<WorkbenchHelpEntry> = workbenches

    fun findHelpScene(id: String?): HelpSceneEntry? {
        val key = id?.trim()?.takeIf(String::isNotEmpty)?.lowercase(Locale.ROOT) ?: return null
        return helpScenesById[key]
    }

    fun listHelpScenes(): List<HelpSceneEntry> = helpScenes
}

/**
 * 离线排障与帮助索引只读仓库：从 `<piRoot>/hotfix/resource/data/help_index.json`（优先）
 * 或 `<piRoot>/resource/data/help_index.json` 读取并按文件签名缓存。
 *
 * 复用项目既有 [AppJson.Lenient]（kotlinx.serialization），零新增三方依赖；
 * 热更副本损坏时自动回退内置副本，缺失或损坏均记录警告并返回 null，不阻塞主流程。
 */
object HelpIndexRepository {

    const val RELATIVE_PATH: String = "resource/data/help_index.json"
    const val DEFAULT_HELP_SLUG: String = "manual"

    private const val HOTFIX_RELATIVE_PATH: String = "hotfix/resource/data/help_index.json"
    private val SAFE_SLUG_REGEX = Regex("^[a-z0-9][a-z0-9/_-]*$")
    private val SAFE_ANCHOR_REGEX = Regex("^[A-Za-z0-9_.-]+$")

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

    fun resolveFile(piRoot: File?): File? = piRoot?.let { root ->
        File(root, HOTFIX_RELATIVE_PATH).takeIf(File::isFile) ?: File(root, RELATIVE_PATH)
    }

    fun load(piRoot: File?): HelpIndexDocument? {
        val root = piRoot ?: return null
        val hotfixFile = File(root, HOTFIX_RELATIVE_PATH)
        if (hotfixFile.isFile) {
            loadFile(hotfixFile)?.let { return it }
            Timber.w("Corrupted hotfix help_index.json detected; falling back to bundled copy")
        }
        val bundledFile = File(root, RELATIVE_PATH)
        if (!bundledFile.isFile) return null
        return loadFile(bundledFile)
    }

    fun findError(piRoot: File?, code: String?): HelpErrorEntry? =
        load(piRoot)?.findError(code)

    fun findWorkbench(piRoot: File?, id: String?): WorkbenchHelpEntry? =
        load(piRoot)?.findWorkbench(id)

    fun listWorkbenches(piRoot: File?): List<WorkbenchHelpEntry> =
        load(piRoot)?.listWorkbenches().orEmpty()

    fun findHelpScene(piRoot: File?, id: String?): HelpSceneEntry? =
        load(piRoot)?.findHelpScene(id)

    fun listHelpScenes(piRoot: File?): List<HelpSceneEntry> =
        load(piRoot)?.listHelpScenes().orEmpty()

    /**
     * 仅使用受信官方域名拼装工作台/离线场景图文详解深链，严守 `help_index.json` 零外链红线。
     */
    fun buildOfficialDocUrl(docSlug: String, docAnchor: String = "", isEnglish: Boolean): String {
        val cleanSlug = docSlug.trim().trim('/').takeIf { SAFE_SLUG_REGEX.matches(it) && ".." !in it }
            ?: DEFAULT_HELP_SLUG
        val cleanAnchor = docAnchor.trim().removePrefix("#").takeIf { SAFE_ANCHOR_REGEX.matches(it) }
        val langPrefix = if (isEnglish) "/en" else ""
        val hash = if (cleanAnchor != null) "#$cleanAnchor" else ""
        return "${ObsErrorStrings.OFFICIAL_DOCS_ORIGIN}$langPrefix/docs/$cleanSlug/$hash"
    }

    internal fun clearCacheForTest() {
        synchronized(lock) {
            cached = null
        }
    }

    private fun loadFile(file: File): HelpIndexDocument? {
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
