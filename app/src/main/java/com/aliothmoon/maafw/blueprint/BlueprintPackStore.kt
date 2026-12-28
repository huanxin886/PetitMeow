package com.aliothmoon.maafw.blueprint

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.project.UnsafeZipEntryException
import com.aliothmoon.maafw.project.ZipSafety
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import kotlinx.coroutines.flow.StateFlow
import timber.log.Timber
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.Locale
import java.util.UUID
import java.util.zip.ZipInputStream
import kotlin.math.abs
import kotlin.math.max

/** 蓝图包来源标识。 */
@Serializable
enum class BlueprintPackSource {
    USER_UPLOAD,
    AI_MCP,
}

/** 蓝图包索引条目元数据（严禁包含原始玩家 UID、账号密钥或本机执行状态）。 */
@Serializable
data class BlueprintPackMeta(
    val packId: String,
    val name: String,
    val source: BlueprintPackSource,
    val islandType: String,
    val blueprintId: String,
    val revision: Int,
    val coordinateVersion: String = BlueprintContractConstants.COORDINATE_VERSION_V1,
    val targetCount: Int,
    val cellCount: Int,
    val protectedCellCount: Int,
    val sha256: String,
    val createdAtMs: Long,
    val updatedAtMs: Long,
    val description: String = "",
)

/** `<piRoot>/overrides/blueprints/index.json` 持久化索引模型。 */
@Serializable
data class BlueprintPackIndex(
    val schemaVersion: Int = BlueprintContractConstants.SCHEMA_VERSION,
    val activePackId: String? = null,
    val packs: List<BlueprintPackMeta> = emptyList(),
)

/** 已从磁盘加载并经二次校验的蓝图包完整句柄。 */
data class BlueprintPackLoaded(
    val meta: BlueprintPackMeta,
    val document: BlueprintDocument,
    val validation: BlueprintValidationResult,
)

/** 蓝图包导入/写入结果（非法包绝不落盘，错误显式向上传播）。 */
sealed class BlueprintPackImportResult {
    data class Success(
        val meta: BlueprintPackMeta,
        val document: BlueprintDocument,
        val validation: BlueprintValidationResult,
        val activated: Boolean,
    ) : BlueprintPackImportResult()

    data class Failure(
        val code: String,
        val message: String,
        val issues: List<BlueprintValidationIssue> = emptyList(),
    ) : BlueprintPackImportResult()
}

/** 删除蓝图包结果（删当前激活包时自动清空激活态，防止静默切到其他蓝图误施工）。 */
data class BlueprintPackDeleteResult(
    val packId: String,
    val wasActive: Boolean,
    val newActivePackId: String?,
)

/** 声明式矩形区域建造/保护指令。 */
data class DeclarativeRectSpec(
    val id: String? = null,
    val gx: Int,
    val gz: Int,
    val width: Int,
    val height: Int,
    val kind: String? = null,
    val operation: String? = null,
    val buildLevel: Int? = null,
    val waterPresent: Boolean? = null,
    val terrainTag: String? = null,
    val catalogId: String? = null,
    val rotationDeg: Int? = null,
    val materialId: String? = null,
    val colorId: String? = null,
    val stampId: String? = null,
    val brushSize: Int? = null,
    val dependsOn: List<String> = emptyList(),
    val extraAttributes: Map<String, String> = emptyMap(),
)

/** 声明式路径线段建造/保护指令（Bresenham 展开为世界格集合）。 */
data class DeclarativeLineSpec(
    val id: String? = null,
    val fromGx: Int,
    val fromGz: Int,
    val toGx: Int,
    val toGz: Int,
    val lineWidth: Int = 1,
    val kind: String? = null,
    val operation: String? = null,
    val buildLevel: Int? = null,
    val waterPresent: Boolean? = null,
    val terrainTag: String? = null,
    val materialId: String? = null,
    val colorId: String? = null,
    val stampId: String? = null,
    val dependsOn: List<String> = emptyList(),
    val extraAttributes: Map<String, String> = emptyMap(),
)

/** 声明式单格建造/保护指令。 */
data class DeclarativeCellSpec(
    val id: String? = null,
    val gx: Int,
    val gz: Int,
    val kind: String? = null,
    val operation: String? = null,
    val buildLevel: Int? = null,
    val waterPresent: Boolean? = null,
    val terrainTag: String? = null,
    val catalogId: String? = null,
    val rotationDeg: Int? = null,
    val materialId: String? = null,
    val colorId: String? = null,
    val stampId: String? = null,
    val brushSize: Int? = null,
    val dependsOn: List<String> = emptyList(),
    val extraAttributes: Map<String, String> = emptyMap(),
)

/** 面向 AI/MCP 的高阶声明式蓝图定义（编译为规范 `BlueprintDocument`）。 */
data class DeclarativeBlueprintSpec(
    val packId: String? = null,
    val blueprintId: String? = null,
    val name: String,
    val islandType: String,
    val description: String = "",
    val revision: Int? = null,
    val metersPerCell: Double = BlueprintContractConstants.DEFAULT_METERS_PER_CELL,
    val scopeRects: List<GridRect> = emptyList(),
    val keepRects: List<GridRect> = emptyList(),
    val rects: List<DeclarativeRectSpec> = emptyList(),
    val lines: List<DeclarativeLineSpec> = emptyList(),
    val cells: List<DeclarativeCellSpec> = emptyList(),
)

/**
 * 星球蓝图包持久化存储与严格导入校验器（`<piRoot>/overrides/blueprints/`）。
 *
 * 设计约束：
 * 1. 目录位于 `overrides/blueprints/`，严格遵循 `PiInstaller` / `ResourceFileManager` 持久化保护红线；
 * 2. 所有写入均为 `tmp -> fsync -> atomic move`，且严禁任何路径穿越或 Zip Slip；
 * 3. 导入前强制经过 `BlueprintJsonCodec` 解码与 `BlueprintValidator` 校验，非法包绝不落盘；
 * 4. 可分享蓝图与本机 `ExecutionJournal` 严格分文件存储，且索引与导出文件严禁出现原始玩家 UID。
 */
class BlueprintPackStore(
    private val piRootProvider: () -> File?,
    private val clockMs: () -> Long = System::currentTimeMillis,
) {
    constructor(piRoot: File, clockMs: () -> Long = System::currentTimeMillis) : this({ piRoot }, clockMs)

    private val ioLock = Any()

    private val indexGuard = GuardedJsonStore(
        storeName = "BlueprintPackStore",
        fileProvider = {
            val root = blueprintsRootOrNull()
                ?: throw IOException("PI root directory is not initialized.")
            File(root, FILE_INDEX)
        },
        decoder = { raw -> storeJson.decodeFromString(BlueprintPackIndex.serializer(), raw) },
        encoder = { index -> storeJson.encodeToString(BlueprintPackIndex.serializer(), index) + "\n" },
        clock = clockMs,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastIndexStorageError: StateFlow<StorageErrorInfo?> = indexGuard.lastStorageError

    /** 索引主备双损坏后置位，阻断自动写盘静默归零覆写；外部修复后重新读取解除。 */
    val isIndexPersistBlocked: Boolean get() = indexGuard.isPersistBlocked

    fun blueprintsRootOrNull(): File? = piRootProvider()?.let { blueprintsRoot(it) }

    /** 列出已存储的蓝图包元数据（可按来源过滤），按更新时间倒序排列。 */
    fun listPacks(sourceFilter: BlueprintPackSource? = null): List<BlueprintPackMeta> = synchronized(ioLock) {
        val index = loadIndexLocked()
        val filtered = if (sourceFilter == null) index.packs else index.packs.filter { it.source == sourceFilter }
        filtered.sortedWith(compareByDescending<BlueprintPackMeta> { it.updatedAtMs }.thenBy { it.packId })
    }

    /** 返回当前激活的蓝图包 ID（若对应文件已丢失则返回 null）。 */
    fun getActivePackId(): String? = synchronized(ioLock) {
        val index = loadIndexLocked()
        val id = index.activePackId ?: return@synchronized null
        if (index.packs.any { it.packId == id } && packFileOrNull(id)?.isFile == true) id else null
    }

    /** 加载当前激活的蓝图包（若未设置或文件缺失返回 null）。 */
    fun getActivePack(): BlueprintPackLoaded? = synchronized(ioLock) {
        val activeId = getActivePackId() ?: return@synchronized null
        loadPackLocked(activeId)
    }

    /** 按 `packId` 加载蓝图包并执行实时结构校验。 */
    fun loadPack(packId: String): BlueprintPackLoaded? = synchronized(ioLock) {
        loadPackLocked(packId)
    }

    /** 读取完整索引快照（包含 `activePackId` 与全部蓝图包元数据）。 */
    fun loadIndex(): BlueprintPackIndex = synchronized(ioLock) {
        loadIndexLocked()
    }

    /** 切换当前激活蓝图包；目标不存在或磁盘文件损坏/校验失败时拒绝激活。 */
    fun setActivePack(packId: String): Result<BlueprintPackMeta> = synchronized(ioLock) {
        runCatching {
            require(isSafePackId(packId)) { "Unsafe blueprint packId rejected: $packId" }
            val loaded = loadPackLocked(packId)
                ?: throw NoSuchElementException("Blueprint pack not found: $packId")
            require(loaded.validation.valid) {
                "Cannot activate invalid blueprint pack '$packId': " +
                    loaded.validation.issues.joinToString("; ") { "${it.code}:${it.message}" }
            }
            val index = loadIndexLocked()
            val updated = index.copy(activePackId = packId)
            saveIndexLocked(updated)
            loaded.meta
        }
    }

    /** 导出便携蓝图 JSON（纯可分享 `BlueprintDocument`，不含本机执行日志或玩家 UID）。 */
    fun exportPackJson(packId: String, pretty: Boolean = true): Result<String> = synchronized(ioLock) {
        runCatching {
            require(isSafePackId(packId)) { "Unsafe blueprint packId rejected: $packId" }
            val loaded = loadPackLocked(packId)
                ?: throw NoSuchElementException("Blueprint pack not found: $packId")
            BlueprintJsonCodec.encodeBlueprint(loaded.document, pretty = pretty)
        }
    }

    /** 删除指定蓝图包；若删的是当前激活包，自动清空 `activePackId` 绝不静默切换。 */
    fun deletePack(packId: String): Result<BlueprintPackDeleteResult> = synchronized(ioLock) {
        runCatching {
            require(isSafePackId(packId)) { "Unsafe blueprint packId rejected: $packId" }
            val index = loadIndexLocked()
            val exists = index.packs.any { it.packId == packId }
            if (!exists) {
                throw NoSuchElementException("Blueprint pack not found: $packId")
            }
            val targetFile = packFileOrNull(packId)
            if (targetFile != null && targetFile.exists() && !targetFile.delete()) {
                throw IOException("Failed to delete blueprint file: ${targetFile.name}")
            }
            val wasActive = index.activePackId == packId
            val nextActive = if (wasActive) null else index.activePackId
            val updated = index.copy(
                activePackId = nextActive,
                packs = index.packs.filterNot { it.packId == packId },
            )
            saveIndexLocked(updated)
            BlueprintPackDeleteResult(
                packId = packId,
                wasActive = wasActive,
                newActivePackId = nextActive,
            )
        }
    }

    /**
     * 导入单文件 JSON 蓝图并严格校验入库；非法或含禁止字段的 JSON 绝不落盘。
     */
    fun importJson(
        rawJson: String,
        name: String? = null,
        source: BlueprintPackSource = BlueprintPackSource.USER_UPLOAD,
        packIdOverride: String? = null,
        activate: Boolean = false,
        description: String = "",
    ): BlueprintPackImportResult {
        if (rawJson.length > MAX_JSON_CHARS) {
            return BlueprintPackImportResult.Failure(
                code = "payload_too_large",
                message = "Blueprint JSON exceeds maximum allowed size ($MAX_JSON_BYTES bytes).",
            )
        }
        val outcome = BlueprintJsonCodec.importAndValidate(rawJson)
        if (outcome.decodeError != null) {
            return BlueprintPackImportResult.Failure(
                code = outcome.decodeError.code.name.lowercase(Locale.ROOT),
                message = outcome.decodeError.message,
            )
        }
        val doc = outcome.document ?: return BlueprintPackImportResult.Failure(
            code = "decode_failed",
            message = "Blueprint JSON decoded to null document.",
        )
        val validation = outcome.validation ?: BlueprintValidator.validate(doc)
        if (!validation.valid) {
            return BlueprintPackImportResult.Failure(
                code = "validation_failed",
                message = validation.issues.joinToString("; ") { "${it.code}: ${it.message}" },
                issues = validation.issues,
            )
        }
        val extraError = validateExtraSafetyRules(doc, packIdOverride)
        if (extraError != null) {
            return extraError
        }
        return persistValidatedDocument(
            document = doc,
            validation = validation,
            name = name?.trim()?.takeIf { it.isNotEmpty() } ?: doc.blueprintId,
            source = source,
            packIdOverride = packIdOverride,
            activate = activate,
            description = description.trim().take(MAX_DESCRIPTION_CHARS),
        )
    }

    /**
     * 安全导入 `.zip` 蓝图包（防 Zip Slip、限条目数与解压总字节数，提取首个合法 `blueprint.json` 或根级 `.json`）。
     * 校验失败绝不向磁盘写入任何文件。
     */
    fun importZip(
        input: InputStream,
        name: String? = null,
        source: BlueprintPackSource = BlueprintPackSource.USER_UPLOAD,
        packIdOverride: String? = null,
        activate: Boolean = false,
        fallbackName: String? = null,
    ): BlueprintPackImportResult {
        val extracted = try {
            extractBlueprintJsonFromZip(input)
        } catch (e: UnsafeZipEntryException) {
            return BlueprintPackImportResult.Failure(
                code = "unsafe_zip",
                message = e.message ?: "Unsafe zip archive rejected.",
            )
        } catch (e: IOException) {
            return BlueprintPackImportResult.Failure(
                code = "zip_read_error",
                message = e.message ?: "Failed to read blueprint zip archive.",
            )
        }
        val resolvedName = name?.trim()?.takeIf { it.isNotEmpty() }
            ?: extracted.suggestedName?.takeIf { it.isNotBlank() }
            ?: fallbackName?.trim()?.takeIf { it.isNotEmpty() }
        return importJson(
            rawJson = extracted.blueprintJson,
            name = resolvedName,
            source = source,
            packIdOverride = packIdOverride,
            activate = activate,
            description = extracted.suggestedDescription.orEmpty(),
        )
    }

    /**
     * 自动识别 `.json` 或 `.zip` 输入流导入蓝图包（依据扩展名或 ZIP 魔数 `PK\x03\x04`）。
     */
    fun importStream(
        input: InputStream,
        fileName: String? = null,
        name: String? = null,
        source: BlueprintPackSource = BlueprintPackSource.USER_UPLOAD,
        packIdOverride: String? = null,
        activate: Boolean = false,
    ): BlueprintPackImportResult {
        val rawBytes = try {
            readBoundedBytes(input, MAX_ZIP_TOTAL_BYTES)
        } catch (e: IOException) {
            return BlueprintPackImportResult.Failure(
                code = "payload_too_large",
                message = e.message ?: "Blueprint input exceeds size limit.",
            )
        }
        if (rawBytes.isEmpty()) {
            return BlueprintPackImportResult.Failure(
                code = "empty_input",
                message = "Blueprint file is empty.",
            )
        }
        val looksZip = isZipMagic(rawBytes) ||
            (fileName?.trim()?.lowercase(Locale.ROOT)?.endsWith(".zip") == true)
        val fileFallbackName = fileName?.substringAfterLast('/')?.substringAfterLast('\\')
            ?.substringBeforeLast('.')?.trim()?.takeIf { it.isNotEmpty() }
        return if (looksZip) {
            importZip(
                input = rawBytes.inputStream(),
                name = name,
                source = source,
                packIdOverride = packIdOverride,
                activate = activate,
                fallbackName = fileFallbackName,
            )
        } else {
            if (rawBytes.size > MAX_JSON_BYTES) {
                return BlueprintPackImportResult.Failure(
                    code = "payload_too_large",
                    message = "Blueprint JSON exceeds maximum size ($MAX_JSON_BYTES bytes).",
                )
            }
            val text = rawBytes.toString(Charsets.UTF_8).removePrefix("\uFEFF")
            val lowerFile = fileName?.trim()?.lowercase(Locale.ROOT).orEmpty()
            val trimmed = text.trimStart()
            val isRoadCsv = lowerFile.endsWith(".csv") || (!trimmed.startsWith("{") && trimmed.contains(","))
            val isIslandRoadsV1 = trimmed.startsWith("{") && trimmed.contains("\"island-roads-v1\"")
            val resolvedName = name?.trim()?.takeIf { it.isNotEmpty() } ?: fileFallbackName
            if (isRoadCsv || isIslandRoadsV1) {
                val matched = BlueprintPaletteMatcher.importRoadPlanOrCsv(
                    rawText = text,
                    blueprintId = packIdOverride?.takeIf { it.isNotBlank() } ?: deriveSafePackId(resolvedName ?: "road_plan"),
                    islandType = "default_island",
                ).getOrElse { err ->
                    return BlueprintPackImportResult.Failure(
                        code = "road_plan_import_error",
                        message = err.message ?: "Failed to import road plan or tileArt CSV.",
                    )
                }
                return saveDocument(
                    document = matched.document,
                    name = resolvedName ?: matched.document.blueprintId,
                    source = source,
                    packIdOverride = packIdOverride,
                    activate = activate,
                )
            }
            importJson(
                rawJson = text,
                name = resolvedName,
                source = source,
                packIdOverride = packIdOverride,
                activate = activate,
            )
        }
    }

    /** 将内存中的 [BlueprintDocument] 规范化编码并原子落盘为蓝图包（供编辑器、一键替换材质与图片匹配导出复用）。 */
    fun saveDocument(
        document: BlueprintDocument,
        name: String,
        source: BlueprintPackSource = BlueprintPackSource.USER_UPLOAD,
        packIdOverride: String? = null,
        activate: Boolean = true,
        description: String = "",
    ): BlueprintPackImportResult {
        val canonicalJson = BlueprintJsonCodec.encodeBlueprint(document, pretty = false)
        return importJson(
            rawJson = canonicalJson,
            name = name,
            source = source,
            packIdOverride = packIdOverride ?: document.blueprintId,
            activate = activate,
            description = description,
        )
    }

    /**
     * 声明式构造并持久化蓝图包（支持 `rects` + `lines` + `cells` + `keepRects` 自动编译为合法 `BlueprintDocument`）。
     */
    fun upsertDeclarativePack(
        spec: DeclarativeBlueprintSpec,
        source: BlueprintPackSource = BlueprintPackSource.AI_MCP,
        activate: Boolean = true,
    ): BlueprintPackImportResult {
        val compiled = compileDeclarativeSpec(spec).getOrElse { err ->
            return BlueprintPackImportResult.Failure(
                code = "compile_error",
                message = err.message ?: "Failed to compile declarative blueprint specification.",
            )
        }
        val canonicalJson = BlueprintJsonCodec.encodeBlueprint(compiled, pretty = false)
        return importJson(
            rawJson = canonicalJson,
            name = spec.name,
            source = source,
            packIdOverride = spec.packId,
            activate = activate,
            description = spec.description,
        )
    }

    /** 读取独立存储的本机 `ExecutionJournal`（与可分享蓝图绝对隔离）。 */
    fun loadJournal(): ExecutionJournal = synchronized(ioLock) {
        val root = blueprintsRootOrNull() ?: return@synchronized ExecutionJournal()
        val file = File(root, FILE_JOURNAL)
        if (!file.isFile) return@synchronized ExecutionJournal()
        val decoded = runCatching {
            BlueprintJsonCodec.decodeJournal(file.readText(Charsets.UTF_8)).getOrNull()
        }.getOrNull()
        ExecutionJournal(decoded?.entries.orEmpty())
    }

    /** 原子持久化本机 `ExecutionJournal`。 */
    @Throws(IOException::class)
    fun saveJournal(journal: ExecutionJournal) = synchronized(ioLock) {
        val root = blueprintsRootOrNull()
            ?: throw IOException("PI root directory is not initialized.")
        val file = File(root, FILE_JOURNAL)
        val payload = (BlueprintJsonCodec.encodeJournal(journal.snapshot(), pretty = true) + "\n")
            .toByteArray(Charsets.UTF_8)
        AtomicFileStore.writeBytesAtomicOrThrow(target = file, bytes = payload, maintainBackup = false)
    }

    /** 将声明式规格编译为标准 `world-cell-v1` [BlueprintDocument]（纯函数便于单测）。 */
    fun compileDeclarativeSpec(spec: DeclarativeBlueprintSpec): Result<BlueprintDocument> = runCatching {
        val cleanName = spec.name.trim()
        require(cleanName.isNotEmpty() && cleanName.length <= MAX_NAME_CHARS) {
            "Blueprint name must be non-empty and <= $MAX_NAME_CHARS chars."
        }
        val cleanIslandType = spec.islandType.trim()
        require(cleanIslandType.isNotEmpty() && cleanIslandType.length <= MAX_NAME_CHARS) {
            "island_type (templateMapKey) must be non-empty and <= $MAX_NAME_CHARS chars."
        }
        require(!UID_PATTERN.containsMatchIn(cleanName) && !UID_PATTERN.containsMatchIn(cleanIslandType)) {
            "Raw player UID patterns are forbidden in blueprint identifiers."
        }
        val resolvedPackId = spec.packId?.trim()?.takeIf { it.isNotEmpty() }
            ?: deriveSafePackId(cleanName)
        require(isSafePackId(resolvedPackId)) { "Unsafe packId rejected: $resolvedPackId" }

        val existing = synchronized(ioLock) { loadIndexLocked().packs.firstOrNull { it.packId == resolvedPackId } }
        val resolvedRevision = spec.revision ?: ((existing?.revision ?: 0) + 1)
        require(resolvedRevision > 0) { "revision must be positive." }

        val resolvedBlueprintId = spec.blueprintId?.trim()?.takeIf { it.isNotEmpty() } ?: resolvedPackId
        require(!UID_PATTERN.containsMatchIn(resolvedBlueprintId)) {
            "Raw player UID patterns are forbidden in blueprintId."
        }

        val protectedZones = ArrayList<GridRect>(spec.keepRects)
        for (rect in spec.scopeRects) {
            require(rect.hasValidBounds()) {
                "Scope rect bounds invalid or overflow 32-bit Int: (${rect.gx},${rect.gz},${rect.width}x${rect.height})."
            }
        }
        for (rect in spec.keepRects) {
            require(rect.hasValidBounds()) {
                "Keep rect bounds invalid or overflow 32-bit Int: (${rect.gx},${rect.gz},${rect.width}x${rect.height})."
            }
        }
        val targets = ArrayList<BlueprintTarget>()
        var autoSeq = 1

        for (rect in spec.rects) {
            val gridRect = GridRect(rect.gx, rect.gz, rect.width, rect.height)
            require(gridRect.hasValidBounds()) {
                "Rect bounds invalid or overflow 32-bit Int: (${rect.gx},${rect.gz},${rect.width}x${rect.height})."
            }
            val op = normalizeOperation(rect.operation)
            if (op == OP_KEEP) {
                protectedZones += gridRect
                continue
            }
            val tid = rect.id?.trim()?.takeIf { it.isNotEmpty() } ?: "rect_${autoSeq++}"
            val (kind, targetSet) = buildTargetSet(
                explicitKind = rect.kind,
                op = op,
                buildLevel = rect.buildLevel,
                waterPresent = rect.waterPresent,
                terrainTag = rect.terrainTag,
                catalogId = rect.catalogId,
                rotationDeg = rect.rotationDeg,
                materialId = rect.materialId,
                colorId = rect.colorId,
                stampId = rect.stampId,
                brushSize = rect.brushSize,
                extraAttributes = rect.extraAttributes,
            )
            targets += BlueprintTarget(
                id = tid,
                kind = kind,
                gx = rect.gx,
                gz = rect.gz,
                width = rect.width,
                height = rect.height,
                set = targetSet,
                dependsOn = rect.dependsOn,
            )
        }

        for (line in spec.lines) {
            require(line.lineWidth in 1..16) { "line_width must be in 1..16." }
            val lineCells = rasterizeLine(line.fromGx, line.fromGz, line.toGx, line.toGz, line.lineWidth)
            require(lineCells.isNotEmpty()) { "Line rasterized to zero cells." }
            val op = normalizeOperation(line.operation)
            if (op == OP_KEEP) {
                for (c in lineCells) {
                    protectedZones += GridRect(c.gx, c.gz, 1, 1)
                }
                continue
            }
            val minGx = lineCells.minOf { it.gx }
            val maxGx = lineCells.maxOf { it.gx }
            val minGz = lineCells.minOf { it.gz }
            val maxGz = lineCells.maxOf { it.gz }
            val lineW = maxGx.toLong() - minGx.toLong() + 1L
            val lineH = maxGz.toLong() - minGz.toLong() + 1L
            require(lineW in 1L..Int.MAX_VALUE.toLong() && lineH in 1L..Int.MAX_VALUE.toLong()) {
                "Line bounding box dimensions overflow 32-bit Int."
            }
            val tid = line.id?.trim()?.takeIf { it.isNotEmpty() } ?: "line_${autoSeq++}"
            val (kind, targetSet) = buildTargetSet(
                explicitKind = line.kind,
                op = op,
                buildLevel = line.buildLevel,
                waterPresent = line.waterPresent,
                terrainTag = line.terrainTag,
                catalogId = null,
                rotationDeg = null,
                materialId = line.materialId,
                colorId = line.colorId,
                stampId = line.stampId,
                brushSize = null,
                extraAttributes = line.extraAttributes,
            )
            targets += BlueprintTarget(
                id = tid,
                kind = kind,
                gx = minGx,
                gz = minGz,
                width = lineW.toInt(),
                height = lineH.toInt(),
                set = targetSet,
                dependsOn = line.dependsOn,
                footprintOffsets = lineCells.map { WorldCell(it.gx - minGx, it.gz - minGz) },
            )
        }

        for (cell in spec.cells) {
            val op = normalizeOperation(cell.operation)
            if (op == OP_KEEP) {
                protectedZones += GridRect(cell.gx, cell.gz, 1, 1)
                continue
            }
            val tid = cell.id?.trim()?.takeIf { it.isNotEmpty() } ?: "cell_${autoSeq++}"
            val (kind, targetSet) = buildTargetSet(
                explicitKind = cell.kind,
                op = op,
                buildLevel = cell.buildLevel,
                waterPresent = cell.waterPresent,
                terrainTag = cell.terrainTag,
                catalogId = cell.catalogId,
                rotationDeg = cell.rotationDeg,
                materialId = cell.materialId,
                colorId = cell.colorId,
                stampId = cell.stampId,
                brushSize = cell.brushSize,
                extraAttributes = cell.extraAttributes,
            )
            targets += BlueprintTarget(
                id = tid,
                kind = kind,
                gx = cell.gx,
                gz = cell.gz,
                width = 1,
                height = 1,
                set = targetSet,
                dependsOn = cell.dependsOn,
            )
        }

        val scope = if (spec.scopeRects.isNotEmpty()) {
            spec.scopeRects
        } else {
            val allBoxes = targets.map { it.boundingRect() } + protectedZones
            require(allBoxes.isNotEmpty()) {
                "Declarative blueprint must specify at least one rect, line, cell, keep_rect, or scope_rect."
            }
            val minGx = allBoxes.minOf { it.gx.toLong() }
            val minGz = allBoxes.minOf { it.gz.toLong() }
            val maxGxExcl = allBoxes.maxOf { it.gxMaxExclusiveLong }
            val maxGzExcl = allBoxes.maxOf { it.gzMaxExclusiveLong }
            val scopeW = maxGxExcl - minGx
            val scopeH = maxGzExcl - minGz
            require(scopeW in 1L..Int.MAX_VALUE.toLong() && scopeH in 1L..Int.MAX_VALUE.toLong()) {
                "Derived blueprint scope dimensions overflow 32-bit Int."
            }
            listOf(GridRect(minGx.toInt(), minGz.toInt(), scopeW.toInt(), scopeH.toInt()))
        }

        BlueprintDocument(
            schemaVersion = BlueprintContractConstants.SCHEMA_VERSION,
            blueprintId = resolvedBlueprintId,
            revision = resolvedRevision,
            templateMapKey = cleanIslandType,
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            metersPerCell = spec.metersPerCell,
            scope = scope,
            protectedZones = protectedZones,
            defaultPolicy = BlueprintContractConstants.DEFAULT_POLICY_KEEP,
            targets = targets,
        )
    }

    private fun persistValidatedDocument(
        document: BlueprintDocument,
        validation: BlueprintValidationResult,
        name: String,
        source: BlueprintPackSource,
        packIdOverride: String?,
        activate: Boolean,
        description: String,
    ): BlueprintPackImportResult = synchronized(ioLock) {
        val root = blueprintsRootOrNull() ?: return@synchronized BlueprintPackImportResult.Failure(
            code = "not_ready",
            message = "PI root directory is not initialized.",
        )
        val resolvedPackId = packIdOverride?.trim()?.takeIf { it.isNotEmpty() }
            ?: deriveSafePackId(document.blueprintId)
        if (!isSafePackId(resolvedPackId)) {
            return@synchronized BlueprintPackImportResult.Failure(
                code = "invalid_pack_id",
                message = "Unsafe blueprint packId rejected: $resolvedPackId",
            )
        }
        val targetFile = try {
            resolveSafePackFile(root, resolvedPackId)
        } catch (e: Exception) {
            return@synchronized BlueprintPackImportResult.Failure(
                code = "invalid_pack_id",
                message = e.message ?: "Pack path escaped overrides/blueprints directory.",
            )
        }

        val canonicalPretty = BlueprintJsonCodec.encodeBlueprint(document, pretty = true) + "\n"
        val payloadBytes = canonicalPretty.toByteArray(Charsets.UTF_8)
        val digestHex = sha256Hex(payloadBytes)
        val uniqueTargetCells = LinkedHashSet<WorldCell>()
        for (target in document.targets) {
            uniqueTargetCells.addAll(target.footprintCells())
        }
        // 使用纯 64 位扫描线求保护区去重并集面积，避免大保护区展开 WorldCell 集合触发 OOM。
        val protectedCellCount = GridRect.unionAreaLong(document.protectedZones)
            .coerceAtMost(MAX_TOTAL_PROTECTED_CELLS)
            .toInt()

        val now = clockMs()
        val index = loadIndexLocked()
        if (indexGuard.isPersistBlocked) {
            return BlueprintPackImportResult.Failure(
                code = "io_error",
                message = "Blocked BlueprintPackStore persist due to unresolved dual corruption in $FILE_INDEX.",
            )
        }
        val existing = index.packs.firstOrNull { it.packId == resolvedPackId }
        val meta = BlueprintPackMeta(
            packId = resolvedPackId,
            name = name.trim().take(MAX_NAME_CHARS).ifEmpty { resolvedPackId },
            source = source,
            islandType = document.templateMapKey,
            blueprintId = document.blueprintId,
            revision = document.revision,
            coordinateVersion = document.coordinateVersion,
            targetCount = document.targets.size,
            cellCount = uniqueTargetCells.size,
            protectedCellCount = protectedCellCount,
            sha256 = digestHex,
            createdAtMs = existing?.createdAtMs ?: now,
            updatedAtMs = now,
            description = description,
        )

        try {
            AtomicFileStore.writeBytesAtomicOrThrow(target = targetFile, bytes = payloadBytes, maintainBackup = false)
            val shouldActivate = activate || (index.activePackId == null && index.packs.isEmpty())
            val nextActiveId = if (shouldActivate) resolvedPackId else index.activePackId
            val nextPacks = index.packs.filterNot { it.packId == resolvedPackId } + meta
            saveIndexLocked(index.copy(activePackId = nextActiveId, packs = nextPacks))
            BlueprintPackImportResult.Success(
                meta = meta,
                document = document,
                validation = validation,
                activated = nextActiveId == resolvedPackId,
            )
        } catch (e: IOException) {
            BlueprintPackImportResult.Failure(
                code = "io_error",
                message = e.message ?: "Failed to persist blueprint pack.",
            )
        }
    }

    private fun validateExtraSafetyRules(
        doc: BlueprintDocument,
        packIdOverride: String?,
    ): BlueprintPackImportResult.Failure? {
        if (packIdOverride != null && !isSafePackId(packIdOverride.trim())) {
            return BlueprintPackImportResult.Failure(
                code = "invalid_pack_id",
                message = "Unsafe blueprint packId rejected: $packIdOverride",
            )
        }
        if (UID_PATTERN.containsMatchIn(doc.blueprintId) || UID_PATTERN.containsMatchIn(doc.templateMapKey)) {
            return BlueprintPackImportResult.Failure(
                code = "forbidden_uid_pattern",
                message = "Shareable blueprint must not contain raw player UID patterns.",
            )
        }
        for (zone in doc.protectedZones) {
            if (!zone.hasValidBounds()) {
                return BlueprintPackImportResult.Failure(
                    code = "invalid_coordinates",
                    message = "Protected zone bounds overflow 32-bit Int or have non-positive dimensions.",
                )
            }
        }
        val protectedUnionArea = GridRect.unionAreaLong(doc.protectedZones)
        if (protectedUnionArea > MAX_TOTAL_PROTECTED_CELLS) {
            return BlueprintPackImportResult.Failure(
                code = "blueprint_too_large",
                message = "Blueprint total protected cells ($protectedUnionArea) exceed limit ($MAX_TOTAL_PROTECTED_CELLS).",
            )
        }
        var totalCells = 0L
        for (target in doc.targets) {
            val op = target.set.extraAttributes?.get("operation")
            if (op != null && op.trim().uppercase(Locale.ROOT) !in ALLOWED_OPERATIONS) {
                return BlueprintPackImportResult.Failure(
                    code = "unsupported_operation",
                    message = "Unsupported target operation '$op' on target '${target.id}'.",
                )
            }
            if (!target.hasValidFootprintCoords()) {
                return BlueprintPackImportResult.Failure(
                    code = "invalid_coordinates",
                    message = "Target '${target.id}' has out-of-range or overflowing coordinates.",
                )
            }
            val estCells = target.estimatedCellCountLong()
            if (estCells > MAX_TOTAL_BLUEPRINT_CELLS.toLong() ||
                totalCells + estCells > MAX_TOTAL_BLUEPRINT_CELLS.toLong()
            ) {
                return BlueprintPackImportResult.Failure(
                    code = "blueprint_too_large",
                    message = "Blueprint total target cells exceed limit ($MAX_TOTAL_BLUEPRINT_CELLS).",
                )
            }
            totalCells += target.footprintCells().size.toLong()
            if (totalCells > MAX_TOTAL_BLUEPRINT_CELLS.toLong()) {
                return BlueprintPackImportResult.Failure(
                    code = "blueprint_too_large",
                    message = "Blueprint total target cells exceed limit ($MAX_TOTAL_BLUEPRINT_CELLS).",
                )
            }
        }
        return null
    }

    private fun loadPackLocked(packId: String): BlueprintPackLoaded? {
        if (!isSafePackId(packId)) return null
        val index = loadIndexLocked()
        val meta = index.packs.firstOrNull { it.packId == packId } ?: return null
        val file = packFileOrNull(packId) ?: return null
        if (!file.isFile) return null
        val raw = runCatching { file.readText(Charsets.UTF_8) }.getOrNull() ?: return null
        val outcome = BlueprintJsonCodec.importAndValidate(raw)
        val doc = outcome.document ?: return null
        val validation = outcome.validation ?: BlueprintValidator.validate(doc)
        return BlueprintPackLoaded(meta = meta, document = doc, validation = validation)
    }

    private fun loadIndexLocked(): BlueprintPackIndex {
        val root = blueprintsRootOrNull() ?: return BlueprintPackIndex()
        val file = File(root, FILE_INDEX)
        val backup = AtomicFileStore.backupFileFor(file)
        // 主备双损坏已被隔离留证且磁盘尚未恢复有效文件时，禁止误将 NotFound 视为首次空盘而解除写保护
        if (indexGuard.isPersistBlocked && !file.exists() && !backup.exists()) {
            return BlueprintPackIndex()
        }
        return indexGuard.load(targetFile = file, nowMs = clockMs()) ?: BlueprintPackIndex()
    }

    @Throws(IOException::class)
    private fun saveIndexLocked(index: BlueprintPackIndex) {
        val root = blueprintsRootOrNull()
            ?: throw IOException("PI root directory is not initialized.")
        val file = File(root, FILE_INDEX)
        indexGuard.saveResult(value = index, targetFile = file, nowMs = clockMs()).getOrThrow()
    }

    private fun packFileOrNull(packId: String): File? {
        val root = blueprintsRootOrNull() ?: return null
        return runCatching { resolveSafePackFile(root, packId) }.getOrNull()
    }

    private data class ZipExtractedPayload(
        val blueprintJson: String,
        val suggestedName: String?,
        val suggestedDescription: String?,
    )

    @Throws(IOException::class)
    private fun extractBlueprintJsonFromZip(input: InputStream): ZipExtractedPayload {
        val candidates = LinkedHashMap<String, ByteArray>()
        var metaPayload: ByteArray? = null
        var entryCount = 0
        var totalBytes = 0L
        val buffer = ByteArray(IO_BUFFER_SIZE)

        ZipInputStream(input).use { zip ->
            while (true) {
                val entry = zip.nextEntry ?: break
                entryCount++
                if (entryCount > MAX_ZIP_ENTRIES) {
                    throw UnsafeZipEntryException("Blueprint zip exceeds max entry count ($MAX_ZIP_ENTRIES).")
                }
                val rawName = entry.name
                if (entry.isDirectory) {
                    if (rawName.trim('/', '\\').isNotEmpty()) {
                        ZipSafety.sanitizeEntryName(rawName)
                    }
                    zip.closeEntry()
                    continue
                }
                val cleanName = ZipSafety.sanitizeEntryName(rawName)
                val segments = cleanName.split('/')
                if (segments.firstOrNull() == "__MACOSX") {
                    zip.closeEntry()
                    continue
                }
                val lower = cleanName.lowercase(Locale.ROOT)
                val fileName = segments.last().lowercase(Locale.ROOT)
                val shouldRead = fileName.endsWith(".json") && segments.size <= 2
                if (!shouldRead) {
                    // 即使跳过非 JSON 文件也必须消费并计入上限，防止 zip-bomb 隐藏在非 JSON 条目中
                    while (true) {
                        val n = zip.read(buffer)
                        if (n <= 0) break
                        totalBytes += n
                        if (totalBytes > MAX_ZIP_TOTAL_BYTES) {
                            throw UnsafeZipEntryException("Blueprint zip exceeds uncompressed limit ($MAX_ZIP_TOTAL_BYTES bytes).")
                        }
                    }
                    zip.closeEntry()
                    continue
                }
                val baos = ByteArrayOutputStream()
                while (true) {
                    val n = zip.read(buffer)
                    if (n <= 0) break
                    totalBytes += n
                    if (totalBytes > MAX_ZIP_TOTAL_BYTES) {
                        throw UnsafeZipEntryException("Blueprint zip exceeds uncompressed limit ($MAX_ZIP_TOTAL_BYTES bytes).")
                    }
                    if (baos.size() + n > MAX_JSON_BYTES) {
                        throw UnsafeZipEntryException("Blueprint JSON entry '$cleanName' exceeds size limit ($MAX_JSON_BYTES bytes).")
                    }
                    baos.write(buffer, 0, n)
                }
                val bytes = baos.toByteArray()
                if (fileName == "pack_meta.json") {
                    metaPayload = bytes
                } else if (fileName != "manifest.json" && fileName != "index.json") {
                    candidates[lower] = bytes
                }
                zip.closeEntry()
            }
        }

        // 优先顺序：根级 blueprint.json -> 1 层子目录 */blueprint.json -> 首个根级 *.json -> 首个 1 层子目录 *.json
        val chosenEntry = candidates.entries.firstOrNull { it.key == "blueprint.json" }
            ?: candidates.entries.firstOrNull { it.key.endsWith("/blueprint.json") }
            ?: candidates.entries.firstOrNull { '/' !in it.key }
            ?: candidates.entries.firstOrNull()
            ?: throw IOException("No valid blueprint .json found inside zip archive.")

        var suggestedName: String? = null
        var suggestedDesc: String? = null
        metaPayload?.let { metaBytes ->
            runCatching {
                val obj = storeJson.parseToJsonElement(metaBytes.toString(Charsets.UTF_8)) as? JsonObject
                suggestedName = (obj?.get("name") as? JsonPrimitive)?.takeIf { it.isString }?.content?.trim()
                suggestedDesc = (obj?.get("description") as? JsonPrimitive)?.takeIf { it.isString }?.content?.trim()
            }
        }
        return ZipExtractedPayload(
            blueprintJson = chosenEntry.value.toString(Charsets.UTF_8).removePrefix("\uFEFF"),
            suggestedName = suggestedName,
            suggestedDescription = suggestedDesc,
        )
    }

    companion object {
        const val BLUEPRINTS_DIR_RELATIVE = "overrides/blueprints"
        const val FILE_INDEX = "index.json"
        const val FILE_JOURNAL = "journal.json"
        const val MAX_PACK_ID_LENGTH = 64
        const val MAX_NAME_CHARS = 80
        const val MAX_DESCRIPTION_CHARS = 300
        const val MAX_JSON_BYTES = 4 * 1024 * 1024
        const val MAX_JSON_CHARS = MAX_JSON_BYTES
        const val MAX_ZIP_ENTRIES = 64
        const val MAX_ZIP_TOTAL_BYTES = 8L * 1024L * 1024L
        const val MAX_TOTAL_BLUEPRINT_CELLS = BlueprintContractConstants.MAX_TOTAL_BLUEPRINT_CELLS
        const val MAX_TOTAL_PROTECTED_CELLS = BlueprintContractConstants.MAX_TOTAL_PROTECTED_CELLS
        private const val IO_BUFFER_SIZE = 32 * 1024

        const val OP_KEEP = "KEEP"
        const val OP_CLEAR = "CLEAR"
        const val OP_PLACE_TILE = "PLACE_TILE"
        const val OP_PLACE_OBJECT = "PLACE_OBJECT"
        const val OP_LEVEL_TERRAIN = "LEVEL_TERRAIN"
        const val OP_WATER_FILL = "WATER_FILL"
        const val OP_WATER_DRAIN = "WATER_DRAIN"

        val ALLOWED_OPERATIONS: Set<String> = setOf(
            OP_KEEP,
            OP_CLEAR,
            OP_PLACE_TILE,
            OP_PLACE_OBJECT,
            OP_LEVEL_TERRAIN,
            OP_WATER_FILL,
            OP_WATER_DRAIN,
        )

        private val PACK_ID_REGEX = Regex("^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
        private val UID_PATTERN = Regex("(?i)(?:^|[^A-Za-z0-9])uid[_-]?\\d{6,}")

        @OptIn(ExperimentalSerializationApi::class)
        private val storeJson = AppJson.Pretty

        fun blueprintsRoot(piRoot: File): File = File(File(piRoot, "overrides"), "blueprints")

        fun isSafePackId(packId: String): Boolean {
            if (packId.isEmpty() || packId.length > MAX_PACK_ID_LENGTH) return false
            if (".." in packId) return false
            if (UID_PATTERN.containsMatchIn(packId)) return false
            return PACK_ID_REGEX.matches(packId)
        }

        fun deriveSafePackId(rawName: String): String {
            val cleaned = rawName.trim()
                .lowercase(Locale.ROOT)
                .replace(Regex("[^a-z0-9._-]+"), "_")
                .trim('_', '-', '.')
                .take(40)
            val base = if (cleaned.isNotEmpty() && cleaned[0].isLetterOrDigit() && !UID_PATTERN.containsMatchIn(cleaned)) {
                cleaned
            } else {
                "bp_${UUID.randomUUID().toString().substring(0, 8)}"
            }
            return base
        }

        private fun normalizeOperation(raw: String?): String? {
            val trimmed = raw?.trim()?.takeIf { it.isNotEmpty() } ?: return null
            val upper = trimmed.uppercase(Locale.ROOT)
            require(upper in ALLOWED_OPERATIONS) {
                "Unsupported operation '$raw'; allowed: ${ALLOWED_OPERATIONS.sorted().joinToString(", ")}"
            }
            return upper
        }

        private fun buildTargetSet(
            explicitKind: String?,
            op: String?,
            buildLevel: Int?,
            waterPresent: Boolean?,
            terrainTag: String?,
            catalogId: String?,
            rotationDeg: Int?,
            materialId: String? = null,
            colorId: String? = null,
            stampId: String? = null,
            brushSize: Int? = null,
            extraAttributes: Map<String, String>,
        ): Pair<String, BlueprintTargetSet> {
            val mergedExtra = LinkedHashMap<String, String>(extraAttributes)
            if (op != null) {
                mergedExtra["operation"] = op
            }
            val cleanExtra = mergedExtra.takeIf { it.isNotEmpty() }
            val resolvedMaterial = materialId?.trim()?.takeIf { it.isNotEmpty() }?.let {
                BlueprintMaterialCatalog.resolve(it)?.id ?: it
            }
            val resolvedColor = colorId?.trim()?.takeIf { it.isNotEmpty() }
                ?: resolvedMaterial?.let { BlueprintMaterialCatalog.findById(it)?.colorGroup }
            val resolvedStamp = stampId?.trim()?.takeIf { it.isNotEmpty() }?.let {
                BlueprintMaterialCatalog.findStampById(it)?.id ?: it
            }
            return when (op) {
                OP_PLACE_OBJECT -> {
                    val cat = catalogId?.trim()?.takeIf { it.isNotEmpty() }
                        ?: throw IllegalArgumentException("Operation PLACE_OBJECT requires non-empty catalog_id.")
                    BlueprintContractConstants.TARGET_KIND_OBJECT to BlueprintTargetSet(
                        catalogId = cat,
                        rotationDeg = rotationDeg,
                        extraAttributes = cleanExtra,
                    )
                }

                OP_WATER_FILL -> BlueprintContractConstants.TARGET_KIND_TERRAIN to BlueprintTargetSet(
                    buildLevel = buildLevel,
                    waterPresent = true,
                    terrainTag = terrainTag,
                    extraAttributes = cleanExtra,
                )

                OP_WATER_DRAIN -> BlueprintContractConstants.TARGET_KIND_TERRAIN to BlueprintTargetSet(
                    buildLevel = buildLevel,
                    waterPresent = false,
                    terrainTag = terrainTag,
                    extraAttributes = cleanExtra,
                )

                OP_CLEAR -> BlueprintContractConstants.TARGET_KIND_TERRAIN to BlueprintTargetSet(
                    buildLevel = buildLevel,
                    waterPresent = waterPresent,
                    terrainTag = terrainTag ?: "cleared",
                    extraAttributes = cleanExtra,
                )

                OP_PLACE_TILE, OP_LEVEL_TERRAIN -> BlueprintContractConstants.TARGET_KIND_TERRAIN to BlueprintTargetSet(
                    buildLevel = buildLevel,
                    waterPresent = waterPresent,
                    terrainTag = terrainTag ?: if (resolvedMaterial != null) "road" else if (buildLevel == null && waterPresent == null) "paved" else null,
                    materialId = resolvedMaterial,
                    colorId = resolvedColor,
                    stampId = resolvedStamp,
                    brushSize = brushSize,
                    extraAttributes = cleanExtra,
                )

                else -> {
                    val resolvedKind = explicitKind?.trim()?.lowercase(Locale.ROOT)
                        ?: if (!catalogId.isNullOrBlank()) {
                            BlueprintContractConstants.TARGET_KIND_OBJECT
                        } else {
                            BlueprintContractConstants.TARGET_KIND_TERRAIN
                        }
                    val targetSet = BlueprintTargetSet(
                        buildLevel = buildLevel,
                        waterPresent = waterPresent,
                        terrainTag = terrainTag,
                        catalogId = catalogId,
                        rotationDeg = rotationDeg,
                        materialId = resolvedMaterial,
                        colorId = resolvedColor,
                        stampId = resolvedStamp,
                        brushSize = brushSize,
                        extraAttributes = cleanExtra,
                    )
                    require(targetSet.hasDeclaredProperty()) {
                        "Blueprint target must declare at least one property (build_level, water_present, terrain_tag, material_id, catalog_id, or operation)."
                    }
                    resolvedKind to targetSet
                }
            }
        }

        /** Bresenham 网格线段光栅化（支持 `lineWidth >= 1`），输出确定性去重世界格列表。 */
        internal fun rasterizeLine(
            fromGx: Int,
            fromGz: Int,
            toGx: Int,
            toGz: Int,
            lineWidth: Int = 1,
        ): List<WorldCell> {
            val dx = abs(toGx.toLong() - fromGx.toLong())
            val dz = abs(toGz.toLong() - fromGz.toLong())
            require(max(dx, dz) <= MAX_TOTAL_BLUEPRINT_CELLS.toLong()) {
                "Line span exceeds maximum allowed length ($MAX_TOTAL_BLUEPRINT_CELLS)."
            }
            val cells = LinkedHashSet<WorldCell>()
            var x0 = fromGx.toLong()
            var z0 = fromGz.toLong()
            val sx = if (x0 < toGx.toLong()) 1L else -1L
            val sz = if (z0 < toGz.toLong()) 1L else -1L
            var err = dx - dz
            val halfLow = (lineWidth - 1) / 2
            val halfHigh = lineWidth - 1 - halfLow
            var guard = 0L
            val maxSteps = max(dx, dz) + 4L
            while (guard++ <= maxSteps) {
                for (oz in -halfLow..halfHigh) {
                    for (ox in -halfLow..halfHigh) {
                        val cx = x0 + ox.toLong()
                        val cz = z0 + oz.toLong()
                        require(cx in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong() && cz in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong()) {
                            "Rasterized line cell overflows 32-bit Int."
                        }
                        cells += WorldCell(gx = cx.toInt(), gz = cz.toInt())
                    }
                }
                if (x0 == toGx.toLong() && z0 == toGz.toLong()) break
                val e2 = 2L * err
                if (e2 > -dz) {
                    err -= dz
                    x0 += sx
                }
                if (e2 < dx) {
                    err += dx
                    z0 += sz
                }
            }
            return cells.sortedWith(compareBy<WorldCell> { it.gz }.thenBy { it.gx })
        }

        private fun resolveSafePackFile(root: File, packId: String): File {
            require(isSafePackId(packId)) { "Unsafe blueprint packId rejected: $packId" }
            return try {
                ZipSafety.resolveSafeTarget(root, "$packId.json")
            } catch (e: UnsafeZipEntryException) {
                throw SecurityException("Blueprint pack path escapes overrides/blueprints: $packId", e)
            }
        }

        private fun isZipMagic(bytes: ByteArray): Boolean =
            bytes.size >= 4 &&
                bytes[0] == 0x50.toByte() &&
                bytes[1] == 0x4B.toByte() &&
                (bytes[2] == 0x03.toByte() || bytes[2] == 0x05.toByte() || bytes[2] == 0x07.toByte())

        @Throws(IOException::class)
        private fun readBoundedBytes(input: InputStream, maxBytes: Long): ByteArray {
            val out = ByteArrayOutputStream()
            val buf = ByteArray(IO_BUFFER_SIZE)
            var total = 0L
            while (true) {
                val n = input.read(buf)
                if (n <= 0) break
                total += n
                if (total > maxBytes) {
                    throw IOException("Input stream exceeds maximum allowed size ($maxBytes bytes).")
                }
                out.write(buf, 0, n)
            }
            return out.toByteArray()
        }
    }
}
