package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.intOrNull
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.Locale
import java.util.zip.Inflater
import kotlin.math.abs

/** 单个候选建造选址与地基评估结果。 */
data class BlueprintSiteCandidate(
    val rank: Int,
    val islandId: String,
    val topLeftGx: Int,
    val topLeftGz: Int,
    val centerGx: Int,
    val centerGz: Int,
    val minGx: Int,
    val maxGx: Int,
    val minGz: Int,
    val maxGz: Int,
    val width: Int,
    val height: Int,
    val targetElevationLayer: Int,
    val totalCells: Int,
    val walkableCells: Int,
    val obstacleCells: Int,
    val flatCells: Int,
    val levelingNeededCells: Int,
    val marginClearRatio: Double,
    val foundationReady: Boolean,
    val score: Double,
)

data class BlueprintSitePlanResult(
    val islandId: String,
    val gridCols: Int,
    val gridRows: Int,
    val gridGxMin: Int,
    val gridGzMin: Int,
    val quadrant: String,
    val candidates: List<BlueprintSiteCandidate>,
)

/**
 * 基于岛屿 BPP 缓存（`bpp_terrain.json` + `grid.bin` + `elevation.bin` + `terrain_zones.bin`）的
 * O(1) 二维前缀和自动选址与地基整平规划器。
 *
 * - 自动在指定方位（`top_right` / `north_east` / `north_west` / `south_east` / `south_west` / `center` / `any`）
 *   扫描全部 `W×H` 候选矩形，优先选出零障碍、零水域、零悬崖、单一高程层且四周留有安全缓冲的纯平地；
 * - 若大尺寸蓝图（如 32×32 钓鱼池）无法完全避开微高差，诚实计算最小地基整平格数（`levelingNeededCells`）。
 */
object BlueprintSitePlanner {
    private val json = Json { ignoreUnknownKeys = true; isLenient = true }

    private const val TZ_BEACH = 1 shl 0
    private const val TZ_FISHING = 1 shl 4
    private const val TZ_CLIFF = 1 shl 5
    private const val TZ_DEEP_SEA = 1 shl 6
    private const val TZ_NAV_WALKABLE = 1 shl 7
    private const val TZ_HAZARD_MASK = TZ_BEACH or TZ_FISHING or TZ_CLIFF or TZ_DEEP_SEA

    fun planBestSites(
        piRoot: File,
        width: Int,
        height: Int,
        islandId: String? = null,
        quadrant: String = "top_right",
        marginCells: Int = 2,
        topK: Int = 3,
    ): Result<BlueprintSitePlanResult> = runCatching {
        require(width in 1..160 && height in 1..160) { "Invalid blueprint footprint: ${width}x${height}" }
        val islandsRoot = File(piRoot, "cache/islands")
        require(islandsRoot.isDirectory) { "No cached islands directory found under PI root." }

        val islandDir = if (!islandId.isNullOrBlank()) {
            require(BlueprintPackStore.isSafePackId(islandId)) { "Unsafe island_id: $islandId" }
            File(islandsRoot, islandId).also {
                require(it.isDirectory) { "Cached island not found: $islandId" }
            }
        } else {
            islandsRoot.listFiles()
                ?.filter { it.isDirectory && File(it, "grid.bin").isFile && File(it, "elevation.bin").isFile }
                ?.maxByOrNull { it.lastModified() }
                ?: error("No cached island with grid.bin + elevation.bin available.")
        }

        var cols = 208
        var rows = 144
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

        val expectedCells = cols * rows
        val gridRaw = decodeBinPayload(File(islandDir, "grid.bin"), "PMGD", expectedCells)
        val elevRaw = decodeBinPayload(File(islandDir, "elevation.bin"), "PMEL", expectedCells)
        val tzFile = File(islandDir, "terrain_zones.bin")
        val tzBits: ByteArray? = if (tzFile.isFile) {
            runCatching { decodeBinPayload(tzFile, "PMTZ", expectedCells) }.getOrNull()
        } else {
            null
        }

        // 构造 2D 前缀和：cleanWalkable、hazard、以及高程 1..3 的分布
        val stride = cols + 1
        val walkPref = IntArray((rows + 1) * stride)
        val hazPref = IntArray((rows + 1) * stride)
        val elevPref = Array(4) { IntArray((rows + 1) * stride) }

        for (r in 0 until rows) {
            for (c in 0 until cols) {
                val i = r * cols + c
                val g = gridRaw[i].toInt() and 0xFF
                val e = elevRaw[i].toInt() and 0xFF
                val tz = tzBits?.get(i)?.toInt()?.and(0xFF) ?: TZ_NAV_WALKABLE
                val isHazard = (g != 0) || ((tz and TZ_HAZARD_MASK) != 0) || (e == 0)
                val isCleanWalk = (!isHazard) && ((tz and TZ_NAV_WALKABLE) != 0)
                val pi = (r + 1) * stride + (c + 1)
                val up = r * stride + (c + 1)
                val left = (r + 1) * stride + c
                val diag = r * stride + c
                walkPref[pi] = walkPref[up] + walkPref[left] - walkPref[diag] + (if (isCleanWalk) 1 else 0)
                hazPref[pi] = hazPref[up] + hazPref[left] - hazPref[diag] + (if (isHazard) 1 else 0)
                for (layer in 1..3) {
                    val hit = if (!isHazard && e == layer) 1 else 0
                    elevPref[layer][pi] =
                        elevPref[layer][up] + elevPref[layer][left] - elevPref[layer][diag] + hit
                }
            }
        }

        fun rectSum(pref: IntArray, c0: Int, r0: Int, c1Excl: Int, r1Excl: Int): Int {
            val xc0 = c0.coerceIn(0, cols)
            val yr0 = r0.coerceIn(0, rows)
            val xc1 = c1Excl.coerceIn(xc0, cols)
            val yr1 = r1Excl.coerceIn(yr0, rows)
            return pref[yr1 * stride + xc1] - pref[yr0 * stride + xc1] - pref[yr1 * stride + xc0] + pref[yr0 * stride + xc0]
        }

        val normQuad = quadrant.trim().lowercase(Locale.ROOT)
        val margin = marginCells.coerceIn(0, 8)
        val minC = when (normQuad) {
            "top_right", "north_east", "ne", "south_east", "se" -> (cols / 2 - width / 2).coerceAtLeast(margin)
            else -> margin
        }
        val maxC = when (normQuad) {
            "top_left", "north_west", "nw", "south_west", "sw" -> (cols / 2).coerceAtMost(cols - width - margin)
            else -> cols - width - margin
        }
        val minR = when (normQuad) {
            "bottom_left", "south_west", "sw", "bottom_right", "south_east", "se" -> (rows / 2 - height / 2).coerceAtLeast(margin)
            else -> margin
        }
        val maxR = when (normQuad) {
            "top_right", "north_east", "ne", "top_left", "north_west", "nw" -> (rows / 2 + 8).coerceAtMost(rows - height - margin)
            else -> rows - height - margin
        }

        val totalCells = width * height
        val rawCandidates = ArrayList<BlueprintSiteCandidate>()
        val step = if (width >= 16 || height >= 16) 2 else 1

        for (r in minR..maxR step step) {
            for (c in minC..maxC step step) {
                val walkCnt = rectSum(walkPref, c, r, c + width, r + height)
                val hazCnt = rectSum(hazPref, c, r, c + width, r + height)
                if (walkCnt == 0) continue

                var bestLayer = 2
                var bestFlat = -1
                for (layer in 1..3) {
                    val cnt = rectSum(elevPref[layer], c, r, c + width, r + height)
                    if (cnt > bestFlat) {
                        bestFlat = cnt
                        bestLayer = layer
                    }
                }
                val levelingNeeded = (totalCells - bestFlat).coerceAtLeast(0)

                val outerW = (width + margin * 2)
                val outerH = (height + margin * 2)
                val outerArea = (outerW * outerH - totalCells).coerceAtLeast(1)
                // 外圈缓冲必须同时校验「同高程层（elevPref[bestLayer]）」，绝不把紧贴断崖低层（elev=1）的可走地面误算为安全缓冲！
                val outerSameElev =
                    rectSum(elevPref[bestLayer], c - margin, r - margin, c + width + margin, r + height + margin) - bestFlat
                val cliffMargin = maxOf(margin, 4)
                val cliffOuterArea = ((width + cliffMargin * 2) * (height + cliffMargin * 2) - totalCells).coerceAtLeast(1)
                val cliffOuterSameElev =
                    rectSum(
                        elevPref[bestLayer],
                        c - cliffMargin,
                        r - cliffMargin,
                        c + width + cliffMargin,
                        r + height + cliffMargin,
                    ) - bestFlat
                val marginRatio = (outerSameElev.toDouble() / outerArea.toDouble()).coerceIn(0.0, 1.0)
                val cliffClearRatio = (cliffOuterSameElev.toDouble() / cliffOuterArea.toDouble()).coerceIn(0.0, 1.0)

                // 方位偏好加分（如 top_right 鼓励贴近东北开阔区中心而非紧贴最外沙滩悬崖边）
                val quadBonus = when (normQuad) {
                    "top_right", "north_east", "ne" -> {
                        val cx = c + width * 0.5
                        val cy = r + height * 0.5
                        ((cx / cols.toDouble()) + (1.0 - cy / rows.toDouble())) * 8.0
                    }
                    "top_left", "north_west", "nw" -> {
                        val cx = c + width * 0.5
                        val cy = r + height * 0.5
                        ((1.0 - cx / cols.toDouble()) + (1.0 - cy / rows.toDouble())) * 8.0
                    }
                    "center" -> {
                        val dx = abs((c + width * 0.5) / cols.toDouble() - 0.5)
                        val dy = abs((r + height * 0.5) / rows.toDouble() - 0.5)
                        (1.0 - (dx + dy)) * 10.0
                    }
                    else -> 0.0
                }

                val score =
                    (walkCnt.toDouble() / totalCells.toDouble()) * 100.0 -
                        (hazCnt.toDouble() / totalCells.toDouble()) * 160.0 -
                        (levelingNeeded.toDouble() / totalCells.toDouble()) * 80.0 +
                        marginRatio * 35.0 +
                        cliffClearRatio * 65.0 +
                        quadBonus

                val topLeftGx = gxMin + c
                val topLeftGz = gzMin + rows - 1 - r
                val minGxCell = topLeftGx
                val maxGxCell = topLeftGx + width - 1
                val maxGzCell = topLeftGz
                val minGzCell = topLeftGz - height + 1
                rawCandidates += BlueprintSiteCandidate(
                    rank = 0,
                    islandId = islandDir.name,
                    topLeftGx = topLeftGx,
                    topLeftGz = topLeftGz,
                    centerGx = Math.floorDiv(minGxCell + maxGxCell, 2),
                    centerGz = Math.floorDiv(minGzCell + maxGzCell, 2),
                    minGx = minGxCell,
                    maxGx = maxGxCell,
                    minGz = minGzCell,
                    maxGz = maxGzCell,
                    width = width,
                    height = height,
                    targetElevationLayer = bestLayer,
                    totalCells = totalCells,
                    walkableCells = walkCnt,
                    obstacleCells = hazCnt,
                    flatCells = bestFlat.coerceAtLeast(0),
                    levelingNeededCells = levelingNeeded,
                    marginClearRatio = marginRatio.coerceIn(0.0, 1.0),
                    foundationReady = (hazCnt == 0 && levelingNeeded == 0),
                    score = score,
                )
            }
        }

        rawCandidates.sortByDescending { it.score }
        val minSep = maxOf(width, height, 10)
        val picked = ArrayList<BlueprintSiteCandidate>(topK.coerceIn(1, 10))
        for (cand in rawCandidates) {
            if (picked.size >= topK.coerceIn(1, 10)) break
            val overlaps = picked.any { prev ->
                abs(prev.centerGx - cand.centerGx) < minSep && abs(prev.centerGz - cand.centerGz) < minSep
            }
            if (!overlaps) {
                picked += cand.copy(rank = picked.size + 1)
            }
        }

        BlueprintSitePlanResult(
            islandId = islandDir.name,
            gridCols = cols,
            gridRows = rows,
            gridGxMin = gxMin,
            gridGzMin = gzMin,
            quadrant = normQuad,
            candidates = picked,
        )
    }

    private fun decodeBinPayload(file: File, expectedMagic: String, minBytes: Int): ByteArray {
        val bytes = file.readBytes()
        require(bytes.size >= 24) { "${file.name} too small (${bytes.size}B)" }
        val magic = String(bytes, 0, 4, Charsets.US_ASCII)
        require(magic == expectedMagic) { "${file.name} bad magic: $magic" }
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
        require(raw.size >= minBytes) { "${file.name} decoded size ${raw.size} < expected $minBytes" }
        return raw
    }
}
