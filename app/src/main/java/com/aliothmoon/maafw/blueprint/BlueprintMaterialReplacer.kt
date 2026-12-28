package com.aliothmoon.maafw.blueprint

/** 单种材质在当前蓝图中的统计汇总（供画布高亮、用量清单与替换前后对比）。 */
data class BlueprintMaterialSummaryItem(
    val materialId: String,
    val nameZh: String,
    val nameEn: String,
    val colorGroup: String,
    val matchArgb: Int,
    val previewArgb: Int,
    val cellCount: Int,
    val brush3x3Count: Int,
    val brush1x1Count: Int,
    val cells: Set<WorldCell>,
)

data class MaterialReplacementOutcome(
    val document: BlueprintDocument,
    val replacedCellCount: Int,
    val skippedProtectedCount: Int,
    val mappingApplied: Map<String, String?>,
    val beforeSummary: List<BlueprintMaterialSummaryItem>,
    val afterSummary: List<BlueprintMaterialSummaryItem>,
    val packed3x3Before: Int,
    val packed3x3After: Int,
    val packed1x1Before: Int,
    val packed1x1After: Int,
)

/** 不可变 50 步撤销/重做历史栈（对齐电脑端 50 步撤回上限）。 */
class BlueprintEditHistory(
    initial: BlueprintDocument,
    private val maxDepth: Int = 50,
) {
    private val undoStack = ArrayDeque<BlueprintDocument>()
    private val redoStack = ArrayDeque<BlueprintDocument>()
    var current: BlueprintDocument = initial
        private set

    val canUndo: Boolean get() = undoStack.isNotEmpty()
    val canRedo: Boolean get() = redoStack.isNotEmpty()
    val undoDepth: Int get() = undoStack.size

    fun push(next: BlueprintDocument) {
        if (next == current) return
        if (undoStack.size >= maxDepth) {
            undoStack.removeFirst()
        }
        undoStack.addLast(current)
        redoStack.clear()
        current = next
    }

    fun undo(): BlueprintDocument? {
        if (undoStack.isEmpty()) return null
        redoStack.addLast(current)
        current = undoStack.removeLast()
        return current
    }

    fun redo(): BlueprintDocument? {
        if (redoStack.isEmpty()) return null
        undoStack.addLast(current)
        current = redoStack.removeLast()
        return current
    }
}

/**
 * 星球蓝图一键替换材质引擎（纯函数、无副作用、默认严守 `protected` KEEP 保护区）。
 *
 * 支持 4 类高频替换：
 * 1. 全图同材质一键替换（`material A -> material B`，或 `toMaterialId = null` 一键清除）；
 * 2. 局部矩形选区替换（仅替换落于 `selectionRect` 内的指定材质）；
 * 3. 按颜色组一键批量替换（如将全部 `red` 族路砖统一改为指定暖色砖）；
 * 4. 未解锁材质一键自动映射替换（按 CIELAB ΔE2000 或加权 RGB 将账号未拥有材质替换成最接近的已拥有材质）。
 */
object BlueprintMaterialReplacer {
    /** 统计蓝图中全部铺装材质的格数、3×3 / 1×1 分布与世界格集合。 */
    fun summarizeMaterials(
        document: BlueprintDocument,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
    ): List<BlueprintMaterialSummaryItem> {
        val cellsByMat = LinkedHashMap<String, MutableSet<WorldCell>>()
        val b3ByMat = HashMap<String, Int>()
        val b1ByMat = HashMap<String, Int>()
        for (t in document.targets) {
            val mat = t.set.materialId?.takeIf { it.isNotBlank() } ?: continue
            val set = cellsByMat.getOrPut(mat) { LinkedHashSet() }
            for (c in t.footprintCells()) {
                set += c
            }
            if (t.width == 3 && t.height == 3 && t.set.brushSize == 3) {
                b3ByMat[mat] = (b3ByMat[mat] ?: 0) + 1
            } else {
                b1ByMat[mat] = (b1ByMat[mat] ?: 0) + t.footprintCells().size
            }
        }
        return cellsByMat.entries
            .map { (matId, cells) ->
                val spec = BlueprintMaterialCatalog.resolve(matId, catalog)
                BlueprintMaterialSummaryItem(
                    materialId = matId,
                    nameZh = spec?.nameZh ?: matId,
                    nameEn = spec?.nameEn ?: matId,
                    colorGroup = spec?.colorGroup ?: "custom",
                    matchArgb = spec?.matchArgb() ?: 0xFF9E9E9E.toInt(),
                    previewArgb = spec?.previewArgb() ?: 0xFFBDBDBD.toInt(),
                    cellCount = cells.size,
                    brush3x3Count = b3ByMat[matId] ?: 0,
                    brush1x1Count = b1ByMat[matId] ?: 0,
                    cells = cells,
                )
            }
            .sortedWith(compareByDescending<BlueprintMaterialSummaryItem> { it.cellCount }.thenBy { it.materialId })
    }

    /** 1 & 2. 全图或局部选区将 `fromMaterialId` 一键替换为 `toMaterialId`（`null` 表示清除）。 */
    fun replaceMaterial(
        document: BlueprintDocument,
        fromMaterialId: String,
        toMaterialId: String?,
        selectionRect: GridRect? = null,
        respectProtected: Boolean = true,
        recompile3x3: Boolean = true,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
    ): MaterialReplacementOutcome {
        val resolvedFrom = BlueprintMaterialCatalog.resolve(fromMaterialId, catalog)?.id ?: fromMaterialId.trim()
        val resolvedTo = toMaterialId?.trim()?.takeIf { it.isNotEmpty() }?.let {
            BlueprintMaterialCatalog.resolve(it, catalog)?.id ?: it
        }
        return applyMaterialMapping(
            document = document,
            mapping = mapOf(resolvedFrom to resolvedTo),
            selectionRect = selectionRect,
            respectProtected = respectProtected,
            recompile3x3 = recompile3x3,
            catalog = catalog,
        )
    }

    /** 3. 按颜色组一键将整组材质替换为指定目标材质。 */
    fun replaceColorGroup(
        document: BlueprintDocument,
        fromColorGroup: String,
        toMaterialId: String?,
        selectionRect: GridRect? = null,
        respectProtected: Boolean = true,
        recompile3x3: Boolean = true,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
    ): MaterialReplacementOutcome {
        val normalizedGroup = fromColorGroup.trim().lowercase()
        val resolvedTo = toMaterialId?.trim()?.takeIf { it.isNotEmpty() }?.let {
            BlueprintMaterialCatalog.resolve(it, catalog)?.id ?: it
        }
        val mapping = LinkedHashMap<String, String?>()
        for (item in summarizeMaterials(document, catalog)) {
            if (item.colorGroup.equals(normalizedGroup, ignoreCase = true) && item.materialId != resolvedTo) {
                mapping[item.materialId] = resolvedTo
            }
        }
        return applyMaterialMapping(
            document = document,
            mapping = mapping,
            selectionRect = selectionRect,
            respectProtected = respectProtected,
            recompile3x3 = recompile3x3,
            catalog = catalog,
        )
    }

    /** 4. 未解锁材质一键自动映射：把所有不在 `unlockedMaterialIds` 中的路砖替换成视觉最接近的已解锁材质。 */
    fun replaceUnsupportedMaterials(
        document: BlueprintDocument,
        unlockedMaterialIds: Set<String>,
        metric: PaletteDistanceMetric = PaletteDistanceMetric.CIELAB_DE2000,
        selectionRect: GridRect? = null,
        respectProtected: Boolean = true,
        recompile3x3: Boolean = true,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
    ): MaterialReplacementOutcome {
        val unlockedSpecs = catalog.filter { it.id in unlockedMaterialIds }
        require(unlockedSpecs.isNotEmpty()) { "unlockedMaterialIds must contain at least one known material." }
        val mapping = LinkedHashMap<String, String?>()
        for (item in summarizeMaterials(document, catalog)) {
            if (item.materialId in unlockedMaterialIds) continue
            val srcSpec = BlueprintMaterialCatalog.resolve(item.materialId, catalog)
            val replacement = if (srcSpec != null) {
                BlueprintPaletteMatcher.findClosestMaterial(
                    r = srcSpec.matchRgb[0],
                    g = srcSpec.matchRgb[1],
                    b = srcSpec.matchRgb[2],
                    candidates = unlockedSpecs,
                    metric = metric,
                )
            } else {
                unlockedSpecs.first()
            }
            mapping[item.materialId] = replacement.id
        }
        return applyMaterialMapping(
            document = document,
            mapping = mapping,
            selectionRect = selectionRect,
            respectProtected = respectProtected,
            recompile3x3 = recompile3x3,
            catalog = catalog,
        )
    }

    /** 画布笔刷涂抹（单格/3×3 改材质或橡皮擦），默认严格跳过保护格并自动重打包 3×3。 */
    fun paintCells(
        document: BlueprintDocument,
        cellsToPaint: Collection<WorldCell>,
        materialId: String?,
        buildLevel: Int = 1,
        respectProtected: Boolean = true,
        recompile3x3: Boolean = true,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
    ): MaterialReplacementOutcome {
        val beforeSummary = summarizeMaterials(document, catalog)
        val (b3Before, b1Before) = countBrushStamps(document)
        val protectedSet = expandProtectedSet(document)
        val resolvedMat = materialId?.trim()?.takeIf { it.isNotEmpty() }?.let {
            BlueprintMaterialCatalog.resolve(it, catalog)?.id ?: it
        }
        val preservedNonRoad = ArrayList<BlueprintTarget>()
        val cellMap = LinkedHashMap<WorldCell, CellRoadPayload>()
        extractRoadAndNonRoad(document, preservedNonRoad, cellMap)

        var changed = 0
        var skippedProtected = 0
        for (wc in cellsToPaint) {
            if (respectProtected && wc in protectedSet) {
                skippedProtected++
                continue
            }
            val prev = cellMap[wc]
            if (resolvedMat == null) {
                if (prev != null) {
                    cellMap.remove(wc)
                    changed++
                }
            } else if (prev == null || prev.materialId != resolvedMat) {
                val spec = BlueprintMaterialCatalog.resolve(resolvedMat, catalog)
                cellMap[wc] = CellRoadPayload(
                    buildLevel = prev?.buildLevel ?: buildLevel,
                    materialId = resolvedMat,
                    colorId = spec?.colorGroup,
                    stampId = prev?.stampId,
                )
                changed++
            }
        }
        val nextDoc = rebuildDocument(document, preservedNonRoad, cellMap, recompile3x3, changed > 0)
        val afterSummary = summarizeMaterials(nextDoc, catalog)
        val (b3After, b1After) = countBrushStamps(nextDoc)
        return MaterialReplacementOutcome(
            document = nextDoc,
            replacedCellCount = changed,
            skippedProtectedCount = skippedProtected,
            mappingApplied = if (changed > 0) mapOf("*brush*" to resolvedMat) else emptyMap(),
            beforeSummary = beforeSummary,
            afterSummary = afterSummary,
            packed3x3Before = b3Before,
            packed3x3After = b3After,
            packed1x1Before = b1Before,
            packed1x1After = b1After,
        )
    }

    /** 按显式映射表批量替换材质并可选重新 3×3 打包（合并因替换而相邻的同色块，显著减少施工步数）。 */
    fun applyMaterialMapping(
        document: BlueprintDocument,
        mapping: Map<String, String?>,
        selectionRect: GridRect? = null,
        respectProtected: Boolean = true,
        recompile3x3: Boolean = true,
        catalog: List<RoadMaterialSpec> = BlueprintMaterialCatalog.builtInMaterials,
    ): MaterialReplacementOutcome {
        val beforeSummary = summarizeMaterials(document, catalog)
        val (b3Before, b1Before) = countBrushStamps(document)
        if (mapping.isEmpty()) {
            return MaterialReplacementOutcome(
                document = document,
                replacedCellCount = 0,
                skippedProtectedCount = 0,
                mappingApplied = emptyMap(),
                beforeSummary = beforeSummary,
                afterSummary = beforeSummary,
                packed3x3Before = b3Before,
                packed3x3After = b3Before,
                packed1x1Before = b1Before,
                packed1x1After = b1Before,
            )
        }

        val protectedSet = expandProtectedSet(document)
        val preservedNonRoad = ArrayList<BlueprintTarget>()
        val cellMap = LinkedHashMap<WorldCell, CellRoadPayload>()
        extractRoadAndNonRoad(document, preservedNonRoad, cellMap)

        var replacedCount = 0
        var skippedProtected = 0
        val effectiveMapping = LinkedHashMap<String, String?>()

        val iter = cellMap.entries.iterator()
        while (iter.hasNext()) {
            val entry = iter.next()
            val wc = entry.key
            val payload = entry.value
            if (!mapping.containsKey(payload.materialId)) continue
            if (selectionRect != null && !selectionRect.contains(wc)) continue
            if (respectProtected && wc in protectedSet) {
                skippedProtected++
                continue
            }
            val dest = mapping[payload.materialId]
            if (dest == payload.materialId) continue
            effectiveMapping[payload.materialId] = dest
            if (dest == null) {
                iter.remove()
            } else {
                val spec = BlueprintMaterialCatalog.resolve(dest, catalog)
                entry.setValue(
                    payload.copy(
                        materialId = dest,
                        colorId = spec?.colorGroup ?: payload.colorId,
                    ),
                )
            }
            replacedCount++
        }

        val nextDoc = rebuildDocument(document, preservedNonRoad, cellMap, recompile3x3, replacedCount > 0)
        val afterSummary = summarizeMaterials(nextDoc, catalog)
        val (b3After, b1After) = countBrushStamps(nextDoc)
        return MaterialReplacementOutcome(
            document = nextDoc,
            replacedCellCount = replacedCount,
            skippedProtectedCount = skippedProtected,
            mappingApplied = effectiveMapping,
            beforeSummary = beforeSummary,
            afterSummary = afterSummary,
            packed3x3Before = b3Before,
            packed3x3After = b3After,
            packed1x1Before = b1Before,
            packed1x1After = b1After,
        )
    }

    private data class CellRoadPayload(
        val buildLevel: Int,
        val materialId: String,
        val colorId: String?,
        val stampId: String?,
    )

    private fun expandProtectedSet(doc: BlueprintDocument): Set<WorldCell> {
        val out = HashSet<WorldCell>()
        for (p in doc.protectedZones) {
            for (dz in 0 until p.height) {
                for (dx in 0 until p.width) {
                    out += WorldCell(p.gx + dx, p.gz + dz)
                }
            }
        }
        return out
    }

    private fun isPureMaterialRoadTarget(t: BlueprintTarget): Boolean =
        t.kind == BlueprintContractConstants.TARGET_KIND_TERRAIN &&
            !t.set.materialId.isNullOrBlank() &&
            t.set.waterPresent == null &&
            t.set.catalogId == null &&
            t.dependsOn.isEmpty() &&
            t.set.extraAttributes.isNullOrEmpty()

    private fun extractRoadAndNonRoad(
        doc: BlueprintDocument,
        preservedNonRoad: MutableList<BlueprintTarget>,
        cellMap: MutableMap<WorldCell, CellRoadPayload>,
    ) {
        for (t in doc.targets) {
            if (!isPureMaterialRoadTarget(t)) {
                preservedNonRoad += t
                continue
            }
            val mat = t.set.materialId!!
            val level = t.set.buildLevel ?: 1
            for (wc in t.footprintCells()) {
                cellMap[wc] = CellRoadPayload(
                    buildLevel = level,
                    materialId = mat,
                    colorId = t.set.colorId,
                    stampId = t.set.stampId,
                )
            }
        }
    }

    private fun rebuildDocument(
        original: BlueprintDocument,
        preservedNonRoad: List<BlueprintTarget>,
        cellMap: Map<WorldCell, CellRoadPayload>,
        recompile3x3: Boolean,
        bumpRevision: Boolean,
    ): BlueprintDocument {
        if (!bumpRevision) return original
        val newTargets = ArrayList<BlueprintTarget>(preservedNonRoad)
        var seq = 1
        data class PackKey(val level: Int, val mat: String, val color: String?, val stamp: String?)
        val grouped = LinkedHashMap<PackKey, MutableSet<WorldCell>>()
        for ((wc, payload) in cellMap) {
            grouped.getOrPut(PackKey(payload.buildLevel, payload.materialId, payload.colorId, payload.stampId)) {
                LinkedHashSet()
            } += wc
        }
        for ((key, avail) in grouped) {
            val centers3x3 = if (recompile3x3 && key.stamp == null && avail.size >= 9) {
                BlueprintPaletteMatcher.packOptimal3x3Centers(avail)
            } else {
                emptyList()
            }
            val covered = HashSet<WorldCell>(centers3x3.size * 9)
            for (c in centers3x3.sortedWith(compareByDescending<WorldCell> { it.gz }.thenBy { it.gx })) {
                for (dz in -1..1) {
                    for (dx in -1..1) {
                        covered += WorldCell(c.gx + dx, c.gz + dz)
                    }
                }
                newTargets += BlueprintTarget(
                    id = "road3_${seq++}",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = c.gx - 1,
                    gz = c.gz - 1,
                    width = 3,
                    height = 3,
                    set = BlueprintTargetSet(
                        buildLevel = key.level,
                        terrainTag = "road",
                        materialId = key.mat,
                        colorId = key.color,
                        brushSize = 3,
                    ),
                )
            }
            for (wc in avail.filter { it !in covered }.sortedWith(compareByDescending<WorldCell> { it.gz }.thenBy { it.gx })) {
                newTargets += BlueprintTarget(
                    id = "road1_${seq++}",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = wc.gx,
                    gz = wc.gz,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(
                        buildLevel = key.level,
                        terrainTag = "road",
                        materialId = key.mat,
                        colorId = key.color,
                        stampId = key.stamp,
                        brushSize = 1,
                    ),
                )
            }
        }

        // 确保 scope 覆盖所有新绘格。
        val scopes = ArrayList<GridRect>(original.scope)
        if (cellMap.isNotEmpty()) {
            val minGx = cellMap.keys.minOf { it.gx }
            val maxGx = cellMap.keys.maxOf { it.gx }
            val minGz = cellMap.keys.minOf { it.gz }
            val maxGz = cellMap.keys.maxOf { it.gz }
            val needExpand = cellMap.keys.any { wc -> scopes.none { it.contains(wc) } }
            if (needExpand) {
                val baseMinGx = minOf(minGx, scopes.minOfOrNull { it.gx } ?: minGx)
                val baseMaxGx = maxOf(maxGx, scopes.maxOfOrNull { it.gx + it.width - 1 } ?: maxGx)
                val baseMinGz = minOf(minGz, scopes.minOfOrNull { it.gz } ?: minGz)
                val baseMaxGz = maxOf(maxGz, scopes.maxOfOrNull { it.gz + it.height - 1 } ?: maxGz)
                scopes.clear()
                scopes += GridRect(baseMinGx, baseMinGz, baseMaxGx - baseMinGx + 1, baseMaxGz - baseMinGz + 1)
            }
        }

        return original.copy(
            revision = original.revision + 1,
            scope = scopes,
            targets = newTargets,
        )
    }

    /**
     * 平移整张蓝图到指定世界格坐标（支持 `top_left` 左上角锚点或 `center` 几何中心锚点），
     * 同步平移全部 `targets`、`scope` 与 `protectedZones` 并递增 `revision`，不改变任何材质或格网结构。
     */
    fun reanchorDocument(
        document: BlueprintDocument,
        targetGx: Int,
        targetGz: Int,
        anchorByCenter: Boolean = false,
    ): BlueprintDocument {
        val allCells = document.targets.flatMap { it.footprintCells() }
        val minGx = allCells.minOfOrNull { it.gx } ?: document.scope.minOfOrNull { it.gx } ?: targetGx
        val maxGx = allCells.maxOfOrNull { it.gx } ?: document.scope.maxOfOrNull { it.gx + it.width - 1 } ?: targetGx
        val minGz = allCells.minOfOrNull { it.gz } ?: document.scope.minOfOrNull { it.gz } ?: targetGz
        val maxGz = allCells.maxOfOrNull { it.gz } ?: document.scope.maxOfOrNull { it.gz + it.height - 1 } ?: targetGz

        val refGx = if (anchorByCenter) Math.floorDiv(minGx + maxGx, 2) else minGx
        val refGz = if (anchorByCenter) Math.floorDiv(minGz + maxGz, 2) else maxGz
        val dx = targetGx - refGx
        val dz = targetGz - refGz
        if (dx == 0 && dz == 0) return document

        return document.copy(
            revision = document.revision + 1,
            scope = document.scope.map { s -> s.copy(gx = s.gx + dx, gz = s.gz + dz) },
            protectedZones = document.protectedZones.map { p -> p.copy(gx = p.gx + dx, gz = p.gz + dz) },
            targets = document.targets.map { t -> t.copy(gx = t.gx + dx, gz = t.gz + dz) },
        )
    }

    private fun countBrushStamps(doc: BlueprintDocument): Pair<Int, Int> {
        var b3 = 0
        var b1 = 0
        for (t in doc.targets) {
            if (t.set.materialId.isNullOrBlank()) continue
            if (t.width == 3 && t.height == 3 && t.set.brushSize == 3) {
                b3++
            } else {
                b1 += t.footprintCells().size
            }
        }
        return b3 to b1
    }
}
