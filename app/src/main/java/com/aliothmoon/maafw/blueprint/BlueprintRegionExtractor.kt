package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.intOrNull
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.Inflater

/**
 * 1:1 区域蓝图提取请求参数：支持从游戏 UBLK 实时缓存（含 4 层真值：高程 F6 + 水体 F7 + 路面 F8 + 白线印花 F11）
 * 或岛屿 BPP 缓存中无损克隆任意矩形建筑群（如左侧 32×32 白线钓鱼池），并平移或自动选址落位到新区域。
 */
data class BlueprintRegionExtractRequest(
    val sourceMinGx: Int,
    val sourceMaxGx: Int,
    val sourceMinGz: Int,
    val sourceMaxGz: Int,
    val name: String,
    val packId: String? = null,
    val islandType: String = "default_island",
    val islandId: String? = null,
    val ublkFile: File? = null,
    val targetTopLeftGx: Int? = null,
    val targetTopLeftGz: Int? = null,
    val autoPlanQuadrant: String? = null,
    val marginCells: Int = 2,
    val baselineElevation: Int? = null,
    val includeElevation: Boolean = true,
    val includeWater: Boolean = true,
    val includeRoads: Boolean = true,
    val includeStamps: Boolean = true,
    val omitBaselineFlat: Boolean = true,
    val pack3x3: Boolean = true,
)

data class BlueprintRegionExtractOutcome(
    val document: BlueprintDocument,
    val sourceKind: String, // "ublk" | "bpp_fallback"
    val sourceWidth: Int,
    val sourceHeight: Int,
    val shiftDx: Int,
    val shiftDz: Int,
    val baselineElevation: Int,
    val elevationCellCount: Int,
    val waterCellCount: Int,
    val roadCellCount: Int,
    val stampCellCount: Int,
    val unknownRoadField8Ids: Set<Int>,
    val autoPlannedSite: BlueprintSiteCandidate? = null,
)

/** 轻量只读 UBLK 解析模型（与 C++ `ublk_parser.cpp` 严格同构，零外部 Protobuf 依赖）。 */
internal class ParsedUblkArchive(
    private val chunks: Map<Pair<Int, Int>, ChunkData>,
) {
    internal data class ChunkData(
        val elev25: ByteArray?,
        val water25: ByteArray?,
        val road16: ByteArray?,
        val stamp16: IntArray?,
    )

    val chunkCount: Int get() = chunks.size

    private fun lookupVertex(vx: Int, vz: Int, pick: (ChunkData) -> ByteArray?): Int? {
        val cx = Math.floorDiv(vx, 4)
        val cz = Math.floorDiv(vz, 4)
        val dx = vx - cx * 4
        val dz = vz - cz * 4
        chunks[cx to cz]?.let { c ->
            val arr = pick(c)
            if (arr != null && arr.size == 25) return arr[dz * 5 + dx].toInt() and 0xFF
        }
        // 5x5 共享边界顶点回退：vx 为 4 的倍数时落在西侧块 dx=4，vz 为 4 的倍数时落在南侧块 dz=4
        if (dx == 0) {
            chunks[(cx - 1) to cz]?.let { c ->
                val arr = pick(c)
                if (arr != null && arr.size == 25) return arr[dz * 5 + 4].toInt() and 0xFF
            }
        }
        if (dz == 0) {
            chunks[cx to (cz - 1)]?.let { c ->
                val arr = pick(c)
                if (arr != null && arr.size == 25) return arr[4 * 5 + dx].toInt() and 0xFF
            }
        }
        if (dx == 0 && dz == 0) {
            chunks[(cx - 1) to (cz - 1)]?.let { c ->
                val arr = pick(c)
                if (arr != null && arr.size == 25) return arr[4 * 5 + 4].toInt() and 0xFF
            }
        }
        return null
    }

    fun elevationAtVertex(vx: Int, vz: Int): Int? = lookupVertex(vx, vz) { it.elev25 }

    fun waterAtVertex(vx: Int, vz: Int): Int? = lookupVertex(vx, vz) { it.water25 }

    fun roadAtCell(gx: Int, gz: Int): Int? {
        val cx = Math.floorDiv(gx, 4)
        val cz = Math.floorDiv(gz, 4)
        val c = chunks[cx to cz] ?: return null
        val arr = c.road16 ?: return null
        if (arr.size != 16) return null
        val dx = gx - cx * 4
        val dz = gz - cz * 4
        return arr[dz * 4 + dx].toInt() and 0xFF
    }

    fun stampAtCell(gx: Int, gz: Int): Int? {
        val cx = Math.floorDiv(gx, 4)
        val cz = Math.floorDiv(gz, 4)
        val c = chunks[cx to cz] ?: return null
        val arr = c.stamp16 ?: return null
        if (arr.size != 16) return null
        val dx = gx - cx * 4
        val dz = gz - cz * 4
        return arr[dz * 4 + dx]
    }

    /** 4 角顶点一致时返回游戏 UI 层数（`F6 + 1`，1..4）；崖壁过渡格返回 `null`。 */
    fun uniformCellBuildLevel(gx: Int, gz: Int): Int? {
        var first: Int? = null
        for (dz in 0..1) {
            for (dx in 0..1) {
                val e = elevationAtVertex(gx + dx, gz + dz) ?: return null
                if (first == null) first = e else if (first != e) return null
            }
        }
        return first?.let { (it + 1).coerceIn(0, 4) }
    }

    /** 返回水体格最低角高程对应层数（用于含瀑布阶差的高台河道定位）。 */
    fun waterCellBuildLevel(gx: Int, gz: Int): Int? {
        var minE: Int? = null
        for (dz in 0..1) {
            for (dx in 0..1) {
                val e = elevationAtVertex(gx + dx, gz + dz) ?: return null
                if (minE == null || e < minE) minE = e
            }
        }
        return minE?.let { (it + 1).coerceIn(0, 4) }
    }

    /** 判定格是否属于内陆河流/水池（至少 3 个角顶点 `F7 == 1`，还原护城河完整岸线与垛口）。 */
    fun isInlandWaterCell(gx: Int, gz: Int): Boolean {
        var count = 0
        for (dz in 0..1) {
            for (dx in 0..1) {
                if (waterAtVertex(gx + dx, gz + dz) == 1) count++
            }
        }
        return count >= 3
    }

    companion object {
        private const val HEADER_BYTES = 40
        private const val MAX_FILE_BYTES = 64 * 1024 * 1024

        fun parse(bytes: ByteArray): Result<ParsedUblkArchive> = runCatching {
            require(bytes.size >= HEADER_BYTES && bytes.size <= MAX_FILE_BYTES) {
                "UBLK byte length out of range: ${bytes.size}"
            }
            require(bytes[0] == 'U'.code.toByte() && bytes[1] == 'B'.code.toByte() &&
                bytes[2] == 'L'.code.toByte() && bytes[3] == 'K'.code.toByte()) {
                "Invalid UBLK magic header"
            }
            val payloadLenRaw = ByteBuffer.wrap(bytes, 36, 4).order(ByteOrder.LITTLE_ENDIAN).int.toLong() and 0xFFFFFFFFL
            val avail = (bytes.size - HEADER_BYTES).toLong()
            require(payloadLenRaw <= avail) { "UBLK payload length $payloadLenRaw exceeds file size $avail" }
            val end = HEADER_BYTES + (if (payloadLenRaw > 0L) payloadLenRaw.toInt() else avail.toInt())

            val chunks = HashMap<Pair<Int, Int>, ChunkData>()
            var pos = HEADER_BYTES
            while (pos < end) {
                val (tag, p1) = readVarint(bytes, pos, end)
                pos = p1
                val fn = (tag ushr 3).toInt()
                val wt = (tag and 7L).toInt()
                if (fn == 1 && wt == 2) {
                    val (lenL, p2) = readVarint(bytes, pos, end)
                    pos = p2
                    val len = lenL.toInt()
                    require(len >= 0 && pos + len <= end) { "Truncated UBLK chunk" }
                    parseChunk(bytes, pos, pos + len, chunks)
                    pos += len
                } else {
                    pos = skipField(bytes, pos, end, wt)
                }
            }
            ParsedUblkArchive(chunks)
        }

        private fun parseChunk(
            buf: ByteArray,
            start: Int,
            end: Int,
            out: MutableMap<Pair<Int, Int>, ChunkData>,
        ) {
            var pos = start
            var hasCoord = false
            var cx = 0
            var cz = 0
            var f6: ByteArray? = null
            var f7: ByteArray? = null
            var f8: ByteArray? = null
            var f11: IntArray? = null

            while (pos < end) {
                val (tag, p1) = readVarint(buf, pos, end)
                pos = p1
                val fn = (tag ushr 3).toInt()
                val wt = (tag and 7L).toInt()
                if (wt == 2) {
                    val (lenL, p2) = readVarint(buf, pos, end)
                    pos = p2
                    val len = lenL.toInt()
                    require(len >= 0 && pos + len <= end) { "Truncated chunk field $fn" }
                    when (fn) {
                        1 -> {
                            val coord = parseCoord(buf, pos, pos + len)
                            cx = coord.first
                            cz = coord.second
                            hasCoord = true
                        }
                        6 -> if (len == 25) f6 = buf.copyOfRange(pos, pos + len)
                        7 -> if (len == 25) f7 = buf.copyOfRange(pos, pos + len)
                        8 -> if (len == 16) f8 = buf.copyOfRange(pos, pos + len)
                        11 -> f11 = parsePackedVarints16(buf, pos, pos + len)
                    }
                    pos += len
                } else {
                    pos = skipField(buf, pos, end, wt)
                }
            }
            if (hasCoord) {
                out[cx to cz] = ChunkData(f6, f7, f8, f11)
            }
        }

        private fun parseCoord(buf: ByteArray, start: Int, end: Int): Pair<Int, Int> {
            var pos = start
            var cx = 0
            var cz = 0
            while (pos < end) {
                val (tag, p1) = readVarint(buf, pos, end)
                pos = p1
                val fn = (tag ushr 3).toInt()
                val wt = (tag and 7L).toInt()
                if (wt == 0) {
                    val (v, p2) = readVarint(buf, pos, end)
                    pos = p2
                    if (fn == 1) cx = v.toInt() else if (fn == 2) cz = v.toInt()
                } else {
                    pos = skipField(buf, pos, end, wt)
                }
            }
            return cx to cz
        }

        private fun parsePackedVarints16(buf: ByteArray, start: Int, end: Int): IntArray? {
            val out = IntArray(16)
            var pos = start
            var count = 0
            while (pos < end && count < 16) {
                val (v, next) = readVarint(buf, pos, end)
                pos = next
                out[count++] = v.toInt()
            }
            return if (count == 16 && pos == end) out else null
        }

        private fun readVarint(buf: ByteArray, start: Int, end: Int): Pair<Long, Int> {
            var pos = start
            var result = 0L
            var shift = 0
            while (pos < end) {
                val b = buf[pos++].toInt() and 0xFF
                result = result or ((b and 0x7F).toLong() shl shift)
                if ((b and 0x80) == 0) return result to pos
                shift += 7
                require(shift < 64) { "Varint overflow" }
            }
            error("Unexpected EOF in varint")
        }

        private fun skipField(buf: ByteArray, start: Int, end: Int, wt: Int): Int = when (wt) {
            0 -> readVarint(buf, start, end).second
            1 -> (start + 8).also { require(it <= end) { "Truncated fixed64" } }
            2 -> {
                val (lenL, p1) = readVarint(buf, start, end)
                (p1 + lenL.toInt()).also { require(it <= end && lenL >= 0) { "Truncated len field" } }
            }
            5 -> (start + 4).also { require(it <= end) { "Truncated fixed32" } }
            else -> error("Unsupported wire type $wt")
        }
    }
}

/**
 * 1:1 星球区域蓝图提取与克隆器：
 * - 自动读取游戏 UBLK（`SceneUgcCache` 或本地快照）中的四层真值（高程、河流、路砖、有向白线印花）；
 * - 缺 UBLK 时平滑回退至 BPP `elevation.bin + grid.bin` 提取地形与水体；
 * - 支持原位提取、定点平移或衔接 `BlueprintSitePlanner` 一键自动选址克隆到开阔平地。
 */
object BlueprintRegionExtractor {
    private val json = Json { ignoreUnknownKeys = true; isLenient = true }

    private val defaultGameUgcDirs = listOf(
        "/storage/emulated/0/Android/data/com.miHoYo.Planet/files/SceneCache/SceneUgcCache",
        "/sdcard/Android/data/com.miHoYo.Planet/files/SceneCache/SceneUgcCache",
    )

    private val knownField8Fallback: Map<Int, String> = mapOf(
        5 to "tile-01-raw-sand",
        9 to "path-cobblestone",
        10 to "tile-11-park-stone",
        13 to "tile-02-farm-soil",
        19 to "tile-15-courtyard-gravel",
        23 to "tile-21-retro-street",
        27 to "tile-09-green-checker",
    )

    fun decodeWhiteLineStamp(rawField11Val: Int): String? {
        if (rawField11Val == 0) return null
        val baseId = rawField11Val and 0x3FFF
        val rot = (rawField11Val ushr 14) and 0x3
        return when (baseId) {
            19 -> if (rot == 1 || rot == 3) "line_h" else "line_v"
            20 -> when (rot) {
                0 -> "tee_e"
                1 -> "tee_s"
                2 -> "tee_w"
                else -> "tee_n"
            }
            21 -> "cross"
            22 -> when (rot) {
                0 -> "corner_se"
                1 -> "corner_sw"
                2 -> "corner_nw"
                else -> "corner_ne"
            }
            23 -> when (rot) {
                0 -> "arc_se"
                1 -> "arc_sw"
                2 -> "arc_nw"
                else -> "arc_ne"
            }
            else -> null
        }
    }

    /** 自动发现最新的有效 UBLK 缓存文件（优先显式文件 -> PI 快照目录 -> 游戏 SceneUgcCache）。 */
    fun discoverLatestUblkFile(piRoot: File?, explicitFile: File? = null, islandId: String? = null): File? {
        if (explicitFile != null && explicitFile.isFile && hasUblkMagic(explicitFile)) {
            return explicitFile
        }
        val candidates = ArrayList<File>()
        if (piRoot != null) {
            val dirs = buildList {
                add(File(piRoot, "overrides/blueprints/snapshots"))
                if (!islandId.isNullOrBlank() && BlueprintPackStore.isSafePackId(islandId)) {
                    add(File(piRoot, "cache/islands/$islandId"))
                }
                add(File(piRoot, "cache/islands"))
            }
            for (d in dirs) {
                if (!d.isDirectory) continue
                d.walkTopDown().maxDepth(2).filter { it.isFile && hasUblkMagic(it) }.forEach { candidates += it }
            }
        }
        for (dirPath in defaultGameUgcDirs) {
            val d = File(dirPath)
            if (!d.isDirectory) continue
            d.listFiles()?.filter { it.isFile && hasUblkMagic(it) }?.forEach { candidates += it }
        }
        return candidates.maxByOrNull { it.lastModified() }
    }

    private fun hasUblkMagic(file: File): Boolean = runCatching {
        if (file.length() < 40L) return false
        val hdr = ByteArray(4)
        file.inputStream().use { if (it.read(hdr) != 4) return false }
        hdr[0] == 'U'.code.toByte() && hdr[1] == 'B'.code.toByte() &&
            hdr[2] == 'L'.code.toByte() && hdr[3] == 'K'.code.toByte()
    }.getOrDefault(false)

    private data class ExtractedCellSpec(
        val buildLevel: Int?,
        val waterPresent: Boolean?,
        val materialId: String?,
        val colorId: String?,
        val stampId: String?,
    ) {
        fun isEmpty(): Boolean =
            buildLevel == null && waterPresent == null && materialId == null && stampId == null
    }

    fun extractRegion(
        piRoot: File?,
        request: BlueprintRegionExtractRequest,
    ): Result<BlueprintRegionExtractOutcome> = runCatching {
        val minGx = minOf(request.sourceMinGx, request.sourceMaxGx)
        val maxGx = maxOf(request.sourceMinGx, request.sourceMaxGx)
        val minGz = minOf(request.sourceMinGz, request.sourceMaxGz)
        val maxGz = maxOf(request.sourceMinGz, request.sourceMaxGz)
        val width = maxGx - minGx + 1
        val height = maxGz - minGz + 1
        require(width in 1..128 && height in 1..128) {
            "Region size ${width}x${height} out of allowed bounds (1..128)."
        }

        val catalogDoc = BlueprintMaterialCatalog.loadFromPiRootOrDefault(piRoot)
        val f8ToMat = HashMap<Int, RoadMaterialSpec>()
        for (m in catalogDoc.materials) {
            m.ublkField8Id?.let { f8ToMat[it] = m }
        }
        for ((f8, matId) in knownField8Fallback) {
            if (f8 !in f8ToMat) {
                BlueprintMaterialCatalog.resolve(matId, catalogDoc.materials)?.let { f8ToMat[f8] = it }
            }
        }

        // 1. 解析目标落位（显式定点 / 自动选址 / 原位）与目标地基基准高程
        var autoSite: BlueprintSiteCandidate? = null
        val destTopLeftGx: Int
        val destTopLeftGz: Int
        if (request.targetTopLeftGx != null && request.targetTopLeftGz != null) {
            destTopLeftGx = request.targetTopLeftGx
            destTopLeftGz = request.targetTopLeftGz
        } else if (!request.autoPlanQuadrant.isNullOrBlank() && piRoot != null) {
            val plan = BlueprintSitePlanner.planBestSites(
                piRoot = piRoot,
                width = width,
                height = height,
                islandId = request.islandId,
                quadrant = request.autoPlanQuadrant,
                marginCells = request.marginCells,
                topK = 3,
            ).getOrThrow()
            autoSite = plan.candidates.firstOrNull()
                ?: error("No valid open build site found for ${width}x${height} in quadrant '${request.autoPlanQuadrant}'.")
            destTopLeftGx = autoSite.topLeftGx
            destTopLeftGz = autoSite.topLeftGz
        } else {
            destTopLeftGx = minGx
            destTopLeftGz = maxGz
        }

        val shiftDx = destTopLeftGx - minGx
        val shiftDz = destTopLeftGz - maxGz
        val baseline = (request.baselineElevation ?: autoSite?.targetElevationLayer ?: 2).coerceIn(0, 4)

        val cellMap = LinkedHashMap<WorldCell, ExtractedCellSpec>()
        val unknownF8 = LinkedHashSet<Int>()
        var elevCount = 0
        var waterCount = 0
        var roadCount = 0
        var stampCount = 0
        val sourceKind: String

        val ublkFile = discoverLatestUblkFile(piRoot, request.ublkFile, request.islandId)
        if (ublkFile != null) {
            val ublk = ParsedUblkArchive.parse(ublkFile.readBytes()).getOrThrow()
            sourceKind = "ublk"
            // 双格网 1:1 真值提取（经 MuMu 实机与 UBLK 二进制双向实锤）：
            // - F6（山体高程）与 F7（河流）作用于 5x5 顶点栅格 (vx, vz)，相对 F8/F11 路面格中心 (gx+0.5, gz+0.5) 偏移 (-0.5, -0.5)；
            // - 1 格宽的高台路面 (gx, gz) 须由 4 个同高程顶点 (gx,gz),(gx+1,gz),(gx,gz+1),(gx+1,gz+1) 共同支撑（2 顶点厚围堰！）；
            // - 直接按原始顶点采样 F6/F7 完整保留 2 顶点厚围堰、单顶点台阶与单顶点岸线垛口，且在道路贴边时自动补齐 +1 东/北支撑顶点。
            val roadCells = HashSet<Pair<Int, Int>>()
            if (request.includeRoads) {
                for (gz in minGz..maxGz) {
                    for (gx in minGx..maxGx) {
                        if ((ublk.roadAtCell(gx, gz) ?: 0) > 0) roadCells += (gx to gz)
                    }
                }
            }
            val needEastBorder = roadCells.any { it.first == maxGx }
            val needNorthBorder = roadCells.any { it.second == maxGz }
            val sampleMaxGx = if (needEastBorder && request.includeElevation) maxGx + 1 else maxGx
            val sampleMaxGz = if (needNorthBorder && request.includeElevation) maxGz + 1 else maxGz

            for (gz in sampleMaxGz downTo minGz) {
                for (gx in minGx..sampleMaxGx) {
                    val insideRoadBox = gx <= maxGx && gz <= maxGz
                    val isWater = request.includeWater && insideRoadBox && (ublk.waterAtVertex(gx, gz) == 1)
                    val f8 = if (request.includeRoads && insideRoadBox) (ublk.roadAtCell(gx, gz) ?: 0) else 0
                    val matSpec = if (f8 > 0) f8ToMat[f8] else null
                    if (f8 > 0 && matSpec == null) unknownF8 += f8
                    val stamp = if (request.includeStamps && insideRoadBox) {
                        ublk.stampAtCell(gx, gz)?.let { decodeWhiteLineStamp(it) }
                    } else {
                        null
                    }
                    val rawElev = ublk.elevationAtVertex(gx, gz)?.let { (it + 1).coerceIn(0, 4) }

                    val hasNonElev = isWater || matSpec != null || stamp != null
                    val emitElev = if (request.includeElevation && rawElev != null) {
                        if (request.omitBaselineFlat && !hasNonElev && rawElev == baseline) null else rawElev
                    } else {
                        null
                    }
                    val waterVal = if (isWater) true else null
                    val spec = ExtractedCellSpec(
                        buildLevel = emitElev,
                        waterPresent = waterVal,
                        materialId = matSpec?.id,
                        colorId = matSpec?.colorGroup,
                        stampId = stamp,
                    )
                    if (spec.isEmpty()) continue
                    if (spec.buildLevel != null && spec.buildLevel != baseline) elevCount++
                    if (spec.waterPresent == true) waterCount++
                    if (spec.materialId != null) roadCount++
                    if (spec.stampId != null) stampCount++
                    cellMap[WorldCell(gx + shiftDx, gz + shiftDz)] = spec
                }
            }
        } else {
            require(piRoot != null) { "Neither UBLK file nor PI root is available for region extraction." }
            sourceKind = "bpp_fallback"
            extractFromBppFallback(
                piRoot = piRoot,
                islandId = request.islandId,
                minGx = minGx,
                maxGx = maxGx,
                minGz = minGz,
                maxGz = maxGz,
                shiftDx = shiftDx,
                shiftDz = shiftDz,
                baseline = baseline,
                includeElevation = request.includeElevation,
                includeWater = request.includeWater,
                omitBaselineFlat = request.omitBaselineFlat,
                outCells = cellMap,
            )
            for (spec in cellMap.values) {
                if (spec.buildLevel != null && spec.buildLevel != baseline) elevCount++
                if (spec.waterPresent == true) waterCount++
            }
        }

        require(cellMap.isNotEmpty()) {
            "No extractable terrain/water/road cells found in source box gx=[$minGx..$maxGx], gz=[$minGz..$maxGz]."
        }

        // 2. 按完全相同属性集分桶并打包最优 3×3 + 1×1（有印花格强制 1×1）
        val grouped = LinkedHashMap<ExtractedCellSpec, MutableSet<WorldCell>>()
        for ((wc, spec) in cellMap) {
            grouped.getOrPut(spec) { LinkedHashSet() } += wc
        }

        val targets = ArrayList<BlueprintTarget>()
        var seq = 1
        for ((spec, cells) in grouped) {
            val centers3x3 = if (request.pack3x3 && spec.stampId == null && cells.size >= 9) {
                BlueprintPaletteMatcher.packOptimal3x3Centers(cells)
            } else {
                emptyList()
            }
            val covered = HashSet<WorldCell>(centers3x3.size * 9)
            val tag = when {
                spec.waterPresent == true -> "water"
                spec.materialId != null -> "road"
                else -> "terrain"
            }
            for (c in centers3x3.sortedWith(compareByDescending<WorldCell> { it.gz }.thenBy { it.gx })) {
                for (dz in -1..1) {
                    for (dx in -1..1) {
                        covered += WorldCell(c.gx + dx, c.gz + dz)
                    }
                }
                targets += BlueprintTarget(
                    id = "clone3_${seq++}",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = c.gx - 1,
                    gz = c.gz - 1,
                    width = 3,
                    height = 3,
                    set = BlueprintTargetSet(
                        buildLevel = spec.buildLevel,
                        waterPresent = spec.waterPresent,
                        terrainTag = tag,
                        materialId = spec.materialId,
                        colorId = spec.colorId,
                        brushSize = 3,
                    ),
                )
            }
            for (wc in cells.filter { it !in covered }.sortedWith(compareByDescending<WorldCell> { it.gz }.thenBy { it.gx })) {
                targets += BlueprintTarget(
                    id = "clone1_${seq++}",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = wc.gx,
                    gz = wc.gz,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(
                        buildLevel = spec.buildLevel,
                        waterPresent = spec.waterPresent,
                        terrainTag = tag,
                        materialId = spec.materialId,
                        colorId = spec.colorId,
                        stampId = spec.stampId,
                        brushSize = 1,
                    ),
                )
            }
        }

        val allDstCells = cellMap.keys
        val scopeRect = GridRect(
            gx = allDstCells.minOf { it.gx },
            gz = allDstCells.minOf { it.gz },
            width = allDstCells.maxOf { it.gx } - allDstCells.minOf { it.gx } + 1,
            height = allDstCells.maxOf { it.gz } - allDstCells.minOf { it.gz } + 1,
        )
        val safeId = request.packId?.takeIf { BlueprintPackStore.isSafePackId(it) }
            ?: run {
                val slug = request.name
                    .lowercase()
                    .replace(Regex("[^a-z0-9._-]+"), "_")
                    .trim('_')
                    .take(48)
                if (slug.isNotEmpty() && BlueprintPackStore.isSafePackId(slug)) slug else "region_clone"
            }

        val doc = BlueprintDocument(
            schemaVersion = BlueprintContractConstants.SCHEMA_VERSION,
            blueprintId = safeId,
            revision = 1,
            templateMapKey = request.islandType.ifBlank { "default_island" },
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            metersPerCell = BlueprintContractConstants.DEFAULT_METERS_PER_CELL,
            scope = listOf(scopeRect),
            protectedZones = emptyList(),
            defaultPolicy = BlueprintContractConstants.DEFAULT_POLICY_KEEP,
            targets = targets,
        )

        BlueprintRegionExtractOutcome(
            document = doc,
            sourceKind = sourceKind,
            sourceWidth = width,
            sourceHeight = height,
            shiftDx = shiftDx,
            shiftDz = shiftDz,
            baselineElevation = baseline,
            elevationCellCount = elevCount,
            waterCellCount = waterCount,
            roadCellCount = roadCount,
            stampCellCount = stampCount,
            unknownRoadField8Ids = unknownF8,
            autoPlannedSite = autoSite,
        )
    }

    private fun extractFromBppFallback(
        piRoot: File,
        islandId: String?,
        minGx: Int,
        maxGx: Int,
        minGz: Int,
        maxGz: Int,
        shiftDx: Int,
        shiftDz: Int,
        baseline: Int,
        includeElevation: Boolean,
        includeWater: Boolean,
        omitBaselineFlat: Boolean,
        outCells: MutableMap<WorldCell, ExtractedCellSpec>,
    ) {
        val islandsRoot = File(piRoot, "cache/islands")
        val islandDir = if (!islandId.isNullOrBlank()) {
            require(BlueprintPackStore.isSafePackId(islandId)) { "Unsafe island_id: $islandId" }
            File(islandsRoot, islandId)
        } else {
            islandsRoot.listFiles()
                ?.filter { it.isDirectory && File(it, "grid.bin").isFile && File(it, "elevation.bin").isFile }
                ?.maxByOrNull { it.lastModified() }
                ?: error("No cached island BPP directory found.")
        }

        var cols = 208
        var rows = 192
        var gxMin = 320
        var gzMin = 128
        val bppFile = File(islandDir, "bpp_terrain.json")
        if (bppFile.isFile) {
            val obj = json.parseToJsonElement(bppFile.readText(Charsets.UTF_8)) as? JsonObject
            if (obj != null) {
                (obj["cols"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }?.let { cols = it }
                (obj["rows"] as? JsonPrimitive)?.intOrNull?.takeIf { it > 0 }?.let { rows = it }
                (obj["grid_gx_min"] as? JsonPrimitive)?.intOrNull?.let { gxMin = it }
                (obj["grid_gz_min"] as? JsonPrimitive)?.intOrNull?.let { gzMin = it }
            }
        }
        val expected = cols * rows
        val gridRaw = decodeBppBin(File(islandDir, "grid.bin"), "PMGD", expected)
        val elevRaw = decodeBppBin(File(islandDir, "elevation.bin"), "PMEL", expected)

        for (gz in maxGz downTo minGz) {
            val r = gzMin + rows - 1 - gz
            if (r !in 0 until rows) continue
            for (gx in minGx..maxGx) {
                val c = gx - gxMin
                if (c !in 0 until cols) continue
                val idx = r * cols + c
                val g = gridRaw[idx].toInt() and 0xFF
                val e = (elevRaw[idx].toInt() and 0xFF).coerceIn(0, 4)
                val isWater = includeWater && (g == 4)
                val emitElev = if (includeElevation) {
                    val effE = if (isWater && e == 0) baseline else e
                    if (omitBaselineFlat && !isWater && effE == baseline) null else effE
                } else {
                    null
                }
                val spec = ExtractedCellSpec(
                    buildLevel = emitElev,
                    waterPresent = if (isWater) true else null,
                    materialId = null,
                    colorId = null,
                    stampId = null,
                )
                if (!spec.isEmpty()) {
                    outCells[WorldCell(gx + shiftDx, gz + shiftDz)] = spec
                }
            }
        }
    }

    private fun decodeBppBin(file: File, expectedMagic: String, minBytes: Int): ByteArray {
        val bytes = file.readBytes()
        require(bytes.size >= 24 && String(bytes, 0, 4, Charsets.US_ASCII) == expectedMagic) {
            "Invalid BPP bin ${file.name}"
        }
        val flags = ByteBuffer.wrap(bytes, 6, 2).order(ByteOrder.LITTLE_ENDIAN).short.toInt() and 0xFFFF
        val payload = bytes.copyOfRange(24, bytes.size)
        val raw = if ((flags and 1) != 0) {
            val inf = Inflater()
            try {
                inf.setInput(payload)
                val out = ByteArrayOutputStream(minBytes)
                val buf = ByteArray(8192)
                while (!inf.finished()) {
                    val n = inf.inflate(buf)
                    if (n == 0) {
                        if (inf.needsInput() || inf.needsDictionary()) break
                    } else {
                        out.write(buf, 0, n)
                    }
                }
                out.toByteArray()
            } finally {
                inf.end()
            }
        } else {
            payload
        }
        require(raw.size >= minBytes) { "${file.name} decoded size ${raw.size} < $minBytes" }
        return raw
    }
}
