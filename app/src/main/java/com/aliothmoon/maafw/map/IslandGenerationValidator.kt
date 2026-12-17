package com.aliothmoon.maafw.map

import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.Inflater

/** `generation.json` 单条产物校验项（与 C++ `IslandGenerationFile` 对齐）。 */
data class IslandGenerationFileEntry(
    val name: String,
    val size: Long,
    val fnv1a64: String,
    val required: Boolean = true,
)

/** `generation.json` 整代发布清单（与 C++ `IslandGenerationManifest` 对齐）。 */
data class IslandGenerationManifest(
    val schemaVersion: Int,
    val islandId: String,
    val generationId: String,
    val rebuildTier: String = "",
    val terrainOnly: Boolean = false,
    val committedAtMs: Long = 0L,
    val files: List<IslandGenerationFileEntry>,
)

/** `elevation.bin` 头部解析结果（24 字节头，magic `"PMEL"`）。 */
data class IslandElevationHeader(
    val version: Int,
    val width: Int,
    val height: Int,
    val compressed: Boolean,
    val payloadSize: Int,
)

/** 岛屿缓存一致性校验结果；不一致时 `valid = false` 且 `needsRebuild = true`。 */
data class IslandCacheVerificationResult(
    val valid: Boolean,
    val manifest: IslandGenerationManifest? = null,
    val reason: String? = null,
    val needsRebuild: Boolean = false,
)

/**
 * 岛屿地图整代清单（`generation.json`）与高程文件（`elevation.bin`）双端校验器（NAV-04 / G-15）。
 * 拆出独立文件以控制 `IslandMapRepository.kt` 体积，算法口径与 C++ `island_cache.cpp` 逐字节一致。
 */
object IslandGenerationValidator {
    const val SUPPORTED_GENERATION_SCHEMA_VERSION = 1
    const val SUPPORTED_ELEVATION_VERSION = 1
    private const val HEADER_BYTES = 24
    private const val MAX_GRID_DIM = 2048
    private const val MAX_GRID_CELLS = 2048L * 2048L
    private const val FNV1A64_OFFSET_BASIS: Long = -3750763034362895579L // 14695981039346656037u
    private const val FNV1A64_PRIME: Long = 1099511628211L

    /** 计算字节数组的 64 位 FNV-1a 16 字符小写十六进制摘要。 */
    fun computeFnv1a64Hex(data: ByteArray, length: Int = data.size): String {
        var h = FNV1A64_OFFSET_BASIS
        for (i in 0 until length) {
            h = h xor (data[i].toLong() and 0xFFL)
            h *= FNV1A64_PRIME
        }
        return java.lang.Long.toUnsignedString(h, 16).padStart(16, '0')
    }

    /** 流式计算文件大小与 64 位 FNV-1a 摘要，避免大文件整块读入堆内存。 */
    fun computeFileFnv1a64Hex(file: File): Pair<Long, String> {
        var h = FNV1A64_OFFSET_BASIS
        var total = 0L
        val buf = ByteArray(32 * 1024)
        FileInputStream(file).use { fis ->
            while (true) {
                val read = fis.read(buf)
                if (read <= 0) break
                total += read
                for (i in 0 until read) {
                    h = h xor (buf[i].toLong() and 0xFFL)
                    h *= FNV1A64_PRIME
                }
            }
        }
        val hex = java.lang.Long.toUnsignedString(h, 16).padStart(16, '0')
        return total to hex
    }

    fun isSafeGenerationFilename(name: String): Boolean {
        if (name.isEmpty() || name == "." || name == ".." || ".." in name) return false
        for (ch in name) {
            if (ch == '/' || ch == '\\' || ch == ':' || ch == '\u0000' || ch.code < 0x20 || ch.code == 0x7F) {
                return false
            }
        }
        return true
    }

    /** 解析并静态校验 `generation.json`。 */
    fun parseGenerationManifest(file: File): Result<IslandGenerationManifest> {
        val raw = runCatching { file.readText(Charsets.UTF_8) }
            .getOrElse { return Result.failure(IllegalArgumentException("Cannot read generation.json: ${it.message}", it)) }
        val element = runCatching { IslandMapRepository.json.parseToJsonElement(raw) }
            .getOrElse { return Result.failure(IllegalArgumentException("Corrupt generation.json: ${it.message}", it)) }
        val obj = element as? JsonObject
            ?: return Result.failure(IllegalArgumentException("Invalid generation.json: expected JSON object"))

        val schemaVersion = (obj["schema_version"] as? JsonPrimitive)?.intOrNull ?: 0
        val islandId = (obj["island_id"] as? JsonPrimitive)?.content?.trim().orEmpty()
        val generationId = (obj["generation_id"] as? JsonPrimitive)?.content?.trim().orEmpty()
        val rebuildTier = (obj["rebuild_tier"] as? JsonPrimitive)?.content?.trim().orEmpty()
        val terrainOnly = (obj["terrain_only"] as? JsonPrimitive)?.booleanOrNull ?: false
        val committedAtMs = (obj["committed_at_ms"] as? JsonPrimitive)?.longOrNull ?: 0L

        if (schemaVersion != SUPPORTED_GENERATION_SCHEMA_VERSION || generationId.isEmpty()) {
            return Result.failure(
                IllegalArgumentException(
                    "Unsupported generation.json schema_version=$schemaVersion or empty generation_id",
                ),
            )
        }
        val filesArr = obj["files"] as? JsonArray
            ?: return Result.failure(IllegalArgumentException("generation.json missing files array"))
        if (filesArr.isEmpty()) {
            return Result.failure(IllegalArgumentException("generation.json files array must not be empty"))
        }

        val entries = ArrayList<IslandGenerationFileEntry>(filesArr.size)
        for (item in filesArr) {
            val itemObj = item as? JsonObject
                ?: return Result.failure(IllegalArgumentException("generation.json contains non-object file entry"))
            val name = (itemObj["name"] as? JsonPrimitive)?.content?.trim().orEmpty()
            val size = (itemObj["size"] as? JsonPrimitive)?.longOrNull ?: -1L
            val fnv1a64 = (itemObj["fnv1a64"] as? JsonPrimitive)?.content?.trim()?.lowercase().orEmpty()
            val required = (itemObj["required"] as? JsonPrimitive)?.booleanOrNull ?: true
            if (!isSafeGenerationFilename(name) || size < 0L || fnv1a64.length != 16 || !fnv1a64.all { it in '0'..'9' || it in 'a'..'f' }) {
                return Result.failure(IllegalArgumentException("Invalid generation.json file entry: $name"))
            }
            entries += IslandGenerationFileEntry(name = name, size = size, fnv1a64 = fnv1a64, required = required)
        }

        val names = entries.mapTo(HashSet()) { it.name }
        if (IslandMapRepository.FILE_PANO_META !in names || IslandMapRepository.FILE_GRID_BIN !in names) {
            return Result.failure(IllegalArgumentException("generation.json missing core declarations (pano_meta.json/grid.bin)"))
        }
        if (!terrainOnly && (IslandMapRepository.FILE_PANO_RECT !in names || IslandMapRepository.FILE_OBJECTS !in names)) {
            return Result.failure(IllegalArgumentException("Visual generation.json missing pano_rect.png or objects.json"))
        }

        return Result.success(
            IslandGenerationManifest(
                schemaVersion = schemaVersion,
                islandId = islandId,
                generationId = generationId,
                rebuildTier = rebuildTier,
                terrainOnly = terrainOnly,
                committedAtMs = committedAtMs,
                files = entries,
            ),
        )
    }

    /** 校验 `elevation.bin` 头部、版本、压缩载荷与目标栅格尺寸一致性。 */
    fun validateElevationBin(
        raw: ByteArray,
        expectedWidth: Int? = null,
        expectedHeight: Int? = null,
    ): Result<IslandElevationHeader> {
        if (raw.size < HEADER_BYTES) {
            return Result.failure(IllegalArgumentException("elevation.bin header shorter than 24 bytes"))
        }
        if (raw[0] != 'P'.code.toByte() ||
            raw[1] != 'M'.code.toByte() ||
            raw[2] != 'E'.code.toByte() ||
            raw[3] != 'L'.code.toByte()
        ) {
            return Result.failure(IllegalArgumentException("elevation.bin magic is not PMEL"))
        }
        val buf = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
        buf.position(4)
        val version = buf.short.toInt() and 0xFFFF
        if (version != SUPPORTED_ELEVATION_VERSION) {
            return Result.failure(IllegalArgumentException("Unsupported elevation.bin version: $version"))
        }
        val flags = buf.short.toInt() and 0xFFFF
        val width = buf.int
        val height = buf.int
        buf.int // reserved / tile_size_px slot
        val payloadSizeLong = buf.int.toLong() and 0xFFFF_FFFFL
        if (width <= 0 || height <= 0 || width > MAX_GRID_DIM || height > MAX_GRID_DIM) {
            return Result.failure(IllegalArgumentException("Invalid elevation.bin dimensions: ${width}x$height"))
        }
        if ((expectedWidth != null && expectedWidth > 0 && width != expectedWidth) ||
            (expectedHeight != null && expectedHeight > 0 && height != expectedHeight)
        ) {
            return Result.failure(
                IllegalArgumentException(
                    "elevation.bin dimensions (${width}x$height) do not match grid (${expectedWidth}x$expectedHeight)",
                ),
            )
        }
        val expectedCells = width.toLong() * height.toLong()
        if (expectedCells > MAX_GRID_CELLS) {
            return Result.failure(IllegalArgumentException("elevation.bin cell count exceeds limit"))
        }
        if (HEADER_BYTES.toLong() + payloadSizeLong != raw.size.toLong()) {
            return Result.failure(IllegalArgumentException("elevation.bin payload length mismatch"))
        }
        val compressed = (flags and 0x01) != 0
        val payloadSize = payloadSizeLong.toInt()
        if (!compressed) {
            if (payloadSizeLong != expectedCells) {
                return Result.failure(IllegalArgumentException("elevation.bin raw payload size mismatch"))
            }
        } else {
            val inflated = inflateExact(raw, HEADER_BYTES, payloadSize, expectedCells.toInt())
                ?: return Result.failure(IllegalArgumentException("elevation.bin zlib payload corrupt or size mismatch"))
            if (inflated != expectedCells.toInt()) {
                return Result.failure(IllegalArgumentException("elevation.bin decompressed size mismatch"))
            }
        }
        return Result.success(
            IslandElevationHeader(
                version = version,
                width = width,
                height = height,
                compressed = compressed,
                payloadSize = payloadSize,
            ),
        )
    }

    /**
     * 校验岛屿目录中的 `generation.json` 与 `elevation.bin` 一致性。
     * - 无 `generation.json` 的旧缓存保持向后兼容（仅校验存在的 `elevation.bin`）；
     * - 存在 `generation.json` 时，逐项校验必需文件存在性、长度与 FNV-1a64，并校验 `elevation.bin` 与 `grid.bin` 尺寸一致。
     */
    fun verifyIslandDirectory(
        dir: File,
        expectedIslandId: String? = null,
    ): IslandCacheVerificationResult {
        val genFile = File(dir, IslandMapRepository.FILE_GENERATION)
        var parsedManifest: IslandGenerationManifest? = null
        if (genFile.isFile) {
            val manifest = parseGenerationManifest(genFile).getOrElse { err ->
                return IslandCacheVerificationResult(
                    valid = false,
                    reason = err.message ?: "Invalid generation.json",
                    needsRebuild = true,
                )
            }
            if (!expectedIslandId.isNullOrBlank() && manifest.islandId.isNotBlank() && manifest.islandId != expectedIslandId) {
                return IslandCacheVerificationResult(
                    valid = false,
                    manifest = manifest,
                    reason = "generation.json island_id '${manifest.islandId}' does not match '$expectedIslandId'",
                    needsRebuild = true,
                )
            }
            for (entry in manifest.files) {
                val target = File(dir, entry.name)
                if (!target.isFile) {
                    if (!entry.required) continue
                    return IslandCacheVerificationResult(
                        valid = false,
                        manifest = manifest,
                        reason = "Missing required file declared in generation.json: ${entry.name}",
                        needsRebuild = true,
                    )
                }
                val (actualSize, actualHash) = runCatching { computeFileFnv1a64Hex(target) }.getOrElse { err ->
                    return IslandCacheVerificationResult(
                        valid = false,
                        manifest = manifest,
                        reason = "Failed to hash ${entry.name}: ${err.message}",
                        needsRebuild = true,
                    )
                }
                if (actualSize != entry.size || actualHash != entry.fnv1a64) {
                    return IslandCacheVerificationResult(
                        valid = false,
                        manifest = manifest,
                        reason = "Cache file mismatch with generation.json: ${entry.name} (expected ${entry.size}/${entry.fnv1a64}, actual $actualSize/$actualHash)",
                        needsRebuild = true,
                    )
                }
            }
            parsedManifest = manifest
        }

        // 若存在 grid.bin 与 pano_meta.json，核对栅格尺寸，并在存在 elevation.bin 时核对其版本与尺寸一致性
        val gridFile = File(dir, IslandMapRepository.FILE_GRID_BIN)
        val gridData = if (gridFile.isFile) {
            runCatching { IslandMapRepository.parseGridBin(gridFile.readBytes()) }.getOrNull()
        } else {
            null
        }
        val metaDims = readMetaGridDimensionsOrNull(File(dir, IslandMapRepository.FILE_PANO_META))
        if (gridData != null && metaDims != null && (gridData.width != metaDims.first || gridData.height != metaDims.second)) {
            return IslandCacheVerificationResult(
                valid = false,
                manifest = parsedManifest,
                reason = "grid.bin dimensions (${gridData.width}x${gridData.height}) do not match pano_meta.json (${metaDims.first}x${metaDims.second})",
                needsRebuild = true,
            )
        }

        val elevFile = File(dir, IslandMapRepository.FILE_ELEVATION_BIN)
        if (elevFile.isFile) {
            val expectedW = gridData?.width ?: metaDims?.first
            val expectedH = gridData?.height ?: metaDims?.second
            val elevBytes = runCatching { elevFile.readBytes() }.getOrElse { err ->
                return IslandCacheVerificationResult(
                    valid = false,
                    manifest = parsedManifest,
                    reason = "Failed to read elevation.bin: ${err.message}",
                    needsRebuild = true,
                )
            }
            val elevCheck = validateElevationBin(elevBytes, expectedWidth = expectedW, expectedHeight = expectedH)
            if (elevCheck.isFailure) {
                return IslandCacheVerificationResult(
                    valid = false,
                    manifest = parsedManifest,
                    reason = elevCheck.exceptionOrNull()?.message ?: "Invalid elevation.bin",
                    needsRebuild = true,
                )
            }
        }

        return IslandCacheVerificationResult(valid = true, manifest = parsedManifest, needsRebuild = false)
    }

    private fun readMetaGridDimensionsOrNull(metaFile: File): Pair<Int, Int>? {
        if (!metaFile.isFile) return null
        return runCatching {
            val el = IslandMapRepository.json.parseToJsonElement(metaFile.readText(Charsets.UTF_8)) as? JsonObject
                ?: return null
            val w = (el["grid_w"] as? JsonPrimitive)?.intOrNull ?: return null
            val h = (el["grid_h"] as? JsonPrimitive)?.intOrNull ?: return null
            if (w > 0 && h > 0) w to h else null
        }.getOrNull()
    }

    private fun inflateExact(
        input: ByteArray,
        offset: Int,
        length: Int,
        expectedBytes: Int,
    ): Int? {
        val inflater = Inflater()
        return try {
            inflater.setInput(input, offset, length)
            val out = ByteArrayOutputStream(expectedBytes)
            val chunk = ByteArray(4096)
            while (!inflater.finished() && out.size() <= expectedBytes) {
                val count = inflater.inflate(chunk)
                if (count <= 0) {
                    if (inflater.needsInput() || inflater.needsDictionary()) break
                } else {
                    out.write(chunk, 0, count)
                }
            }
            if (inflater.finished()) out.size() else null
        } catch (_: Exception) {
            null
        } finally {
            inflater.end()
        }
    }
}
