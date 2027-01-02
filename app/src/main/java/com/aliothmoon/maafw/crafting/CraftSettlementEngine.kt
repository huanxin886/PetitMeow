package com.aliothmoon.maafw.crafting

import com.aliothmoon.maafw.backpack.BackpackInventoryState
import com.aliothmoon.maafw.backpack.BackpackInventoryStore
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.BagSectionState
import com.aliothmoon.maafw.backpack.BalanceDecision
import com.aliothmoon.maafw.backpack.INVENTORY_MAX_STARS
import com.aliothmoon.maafw.backpack.InventoryBalanceLedger
import com.aliothmoon.maafw.backpack.SettlementCursor
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingBackpackStore
import kotlinx.serialization.Serializable
import timber.log.Timber

/**
 * 工作台单行材料观测快照（对齐上游 PR #1941 `craft.rs` `Material(name, need, held?)`）。
 *
 * - [name]：工作台详情页读取到的材料名称；
 * - [need]：单件家具所需该材料件数（不含批量倍数）；
 * - [held]：制作前工作台界面读取到的玩家持有总量（缺失时仍允许按已知余额扣减）。
 */
@Serializable
data class CraftMaterialReading(
    val name: String,
    val need: Int,
    val held: Int? = null,
)

/**
 * 单次已确认制作批次记录（对齐上游 PR #1941 `craft_queue.py` `batches[]` / `craft.rs` `Batch`）。
 */
@Serializable
data class CraftBatchReport(
    val id: String,
    val made: Int,
    val startUs: Long,
    val endUs: Long,
    val materials: List<CraftMaterialReading> = emptyList(),
)

/** 经过配方核验后的单条材料扣减项（对齐上游 `inventory.rs` `Debit`）。 */
data class CraftBatchDebit(
    val materialId: String,
    val units: Int,
    val held: Int? = null,
)

/** 结算被拒绝时的显式错误分类（对齐上游 `settlement.rs` `SettlementError`）。 */
enum class CraftSettlementError {
    INVALID_REPORT,
    OUTDATED,
    STORAGE_FAILED,
}

/** 单次自动制作批次结算结果摘要。 */
data class CraftSettlementOutcome(
    val appliedBatches: Int = 0,
    val totalBatches: Int = 0,
    val needsReview: Boolean = false,
    val debitedMaterials: Map<String, Int> = emptyMap(),
    val producedItems: Map<String, Int> = emptyMap(),
    val skippedAsReplay: Boolean = false,
    val error: CraftSettlementError? = null,
) {
    val isSuccess: Boolean get() = error == null
}

/**
 * 自动制作按批配方核验、原料扣减与成品入库结算引擎（严格移植上游 PR #1941 `craft.rs` + `settlement.rs` + `inventory.rs`）。
 *
 * 核心不变量：
 * 1. **配方全匹配 + swap-remove 一次性消费**：按 `CraftMaterialCatalog` 家具配方逐项核验 `name + need`，
 *    每条观测记录被命中后立刻 swap-remove，杜绝同名材料重复扣除或残缺配方误扣；任一槽位不匹配即拒绝扣料并置 `needsReview = true`；
 * 2. **微秒双时间戳区间裁决**：复用 [InventoryBalanceLedger.decide] 与 [InventoryBalanceLedger.decideAddition]，
 *    迟到扫描已覆盖（`COVERED`）幂等跳过，与并发手动改库重叠（`REVIEW`）保留原值并提示复核；
 * 3. **串行游标跨重启幂等**：在 [BackpackInventoryState.balances] 的 `applied["craft"]` 同盘原子写入 [SettlementCursor]，
 *    仅结算新增批次后缀，重放同一报告零双扣，早于已结算游标的旧会话直接拒收（[CraftSettlementError.OUTDATED]）；
 * 4. **多星级食材保守原则**：工作台不报星级，3 星生物类烹饪食材仅在唯一正星级且与 `held`（若提供）一致时扣减，
 *    多星级并存或总量不符一律保留原库存并标 `needsReview = true`。
 */
object CraftSettlementEngine {
    const val SOURCE_CRAFT: String = "craft"
    const val MAX_SINGLE_BATCH_MADE: Int = 99

    /**
     * 按家具制作配方严格核验单批次 `materials` 列表（swap-remove 式一次性消费）。
     *
     * @param expectedName 报告行中的家具名；非空时必须与图鉴内家具名完全一致，防止错页制作误入库/误扣料。
     * @return 完整匹配时返回按配方顺序排列的扣减清单；任意不匹配返回 `null`（绝不部分扣减）。
     */
    fun verifyBatchMaterials(
        batch: CraftBatchReport,
        catalog: CraftMaterialCatalog,
        expectedName: String? = null,
    ): List<CraftBatchDebit>? {
        val piece = verifyPiece(batch.id, expectedName, catalog) ?: return null
        if (batch.made !in 1..MAX_SINGLE_BATCH_MADE) return null
        if (batch.materials.size != piece.craft.size) return null

        val remaining = ArrayList<CraftMaterialReading>(batch.materials.size)
        remaining.addAll(batch.materials)
        val debits = ArrayList<CraftBatchDebit>(piece.craft.size)

        for ((matId, recipeNeed) in piece.craft) {
            if (recipeNeed <= 0) return null
            val canonicalName = catalog.materialName(matId).trim()
            if (canonicalName.isEmpty()) return null
            val matchIndex = remaining.indexOfFirst { reading ->
                reading.name.trim() == canonicalName && reading.need == recipeNeed
            }
            if (matchIndex < 0) return null

            // swap-remove 一次性消费：防止同名或重复观测行被多个配方槽位复用
            val matched = remaining[matchIndex]
            val lastIdx = remaining.lastIndex
            if (matchIndex != lastIdx) {
                remaining[matchIndex] = remaining[lastIdx]
            }
            remaining.removeAt(lastIdx)

            val totalUnits = recipeNeed.toLong() * batch.made.toLong()
            if (totalUnits <= 0L || totalUnits > BackpackInventoryStore.MAX_COUNT.toLong()) {
                return null
            }
            debits.add(
                CraftBatchDebit(
                    materialId = matId,
                    units = totalUnits.toInt(),
                    held = matched.held,
                ),
            )
        }
        return debits
    }

    /**
     * 幂等结算一次累积制作报告：校验报告结构、游标推进、成品入库与原料扣减，并在同一存储锁内原子提交。
     */
    fun settleReport(
        session: String,
        lines: List<CraftReportLine>,
        batches: List<CraftBatchReport>,
        catalog: CraftMaterialCatalog,
        backpackStore: BackpackInventoryStore,
        cookingStore: CookingBackpackStore? = null,
        source: String = SOURCE_CRAFT,
        nowMs: Long = System.currentTimeMillis(),
    ): CraftSettlementOutcome {
        val cleanSession = session.trim()
        val cleanSource = source.trim()
        if (cleanSession.isEmpty() || cleanSource.isEmpty() || batches.isEmpty()) {
            return CraftSettlementOutcome(totalBatches = batches.size, error = CraftSettlementError.INVALID_REPORT)
        }
        if (lines.size > MAX_CRAFT_KINDS) {
            return CraftSettlementOutcome(totalBatches = batches.size, error = CraftSettlementError.INVALID_REPORT)
        }

        // 校验 queue 行唯一性、数量合法性，以及 batches 累积和与 queue[].made 严格对齐
        val linesById = LinkedHashMap<String, CraftReportLine>(lines.size)
        for (line in lines) {
            val id = line.id.trim()
            if (id.isEmpty() || id in linesById) {
                return CraftSettlementOutcome(totalBatches = batches.size, error = CraftSettlementError.INVALID_REPORT)
            }
            if (line.count !in 1..MAX_CRAFT_COUNT || line.made < 0 || line.made > line.count) {
                return CraftSettlementOutcome(totalBatches = batches.size, error = CraftSettlementError.INVALID_REPORT)
            }
            linesById[id] = line
        }

        val batchTotals = HashMap<String, Int>(lines.size)
        var prevEndUs = 0L
        for (batch in batches) {
            val id = batch.id.trim()
            if (batch.made !in 1..MAX_SINGLE_BATCH_MADE || id !in linesById) {
                return CraftSettlementOutcome(totalBatches = batches.size, error = CraftSettlementError.INVALID_REPORT)
            }
            if (batch.startUs <= 0L || batch.startUs < prevEndUs || batch.endUs < batch.startUs) {
                return CraftSettlementOutcome(totalBatches = batches.size, error = CraftSettlementError.INVALID_REPORT)
            }
            prevEndUs = batch.endUs
            batchTotals[id] = (batchTotals[id] ?: 0) + batch.made
        }
        for ((id, line) in linesById) {
            if ((batchTotals[id] ?: 0) != line.made) {
                return CraftSettlementOutcome(totalBatches = batches.size, error = CraftSettlementError.INVALID_REPORT)
            }
        }

        val initialReview = lines.any { line ->
            line.state == CraftReportLine.STATE_UNKNOWN || line.state == CraftReportLine.STATE_WORKING
        }
        val cookingSnapshot = cookingStore?.ensureLoaded()

        var validationError: CraftSettlementError? = null
        var skippedAsReplay = false
        var appliedCount = 0
        var finalReview = initialReview
        val totalDebited = LinkedHashMap<String, Int>()
        val totalProduced = LinkedHashMap<String, Int>()
        val pendingCookingOps = ArrayList<CookingMutation>()

        val persistResult = backpackStore.mutateAtomic(nowMs = nowMs) { cur ->
            val cursor = cur.balances.applied[cleanSource]
            var review = initialReview
            var skip = 0
            if (cursor != null) {
                if (cursor.session == cleanSession) {
                    review = review || cursor.review
                    skip = cursor.batches
                    if (skip <= 0 || (skip <= batches.size && batches[skip - 1].endUs != cursor.endUs)) {
                        validationError = CraftSettlementError.INVALID_REPORT
                        return@mutateAtomic cur
                    }
                } else if (batches.first().startUs <= cursor.endUs) {
                    validationError = CraftSettlementError.OUTDATED
                    return@mutateAtomic cur
                }
            }

            if (skip >= batches.size) {
                skippedAsReplay = true
                finalReview = review
                return@mutateAtomic cur
            }

            val workingSections = LinkedHashMap<String, BagSectionState>(cur.sections)
            var workingBalances = cur.balances
            val workingCooking = cookingSnapshot?.ingredients
                ?.mapValuesTo(LinkedHashMap()) { (_, counts) -> counts.toMutableList() }
                ?: LinkedHashMap()
            val cookingUnread = cookingSnapshot?.unreadLevels
                ?.mapValuesTo(LinkedHashMap()) { (_, lvls) -> lvls.toMutableSet() }
                ?: LinkedHashMap()
            val cookingUnresolved = cookingSnapshot?.unresolved.orEmpty()

            for (idx in skip until batches.size) {
                val batch = batches[idx]
                val batchId = batch.id.trim()
                val lineName = linesById[batchId]?.name
                val verifiedPiece = verifyPiece(batchId, lineName, catalog)

                // 1) 成品入库（仅当配方 ID 与名称均通过图鉴核验）
                if (verifiedPiece == null) {
                    review = true
                } else {
                    val produceResult = produceFurniture(
                        sections = workingSections,
                        balances = workingBalances,
                        itemId = batchId,
                        units = batch.made,
                        startUs = batch.startUs,
                        endUs = batch.endUs,
                        nowMs = nowMs,
                    )
                    workingBalances = produceResult.balances
                    if (produceResult.decision == BalanceDecision.REVIEW) {
                        review = true
                    } else if (produceResult.decision == BalanceDecision.APPLY) {
                        totalProduced[batchId] = (totalProduced[batchId] ?: 0) + batch.made
                    }
                }

                // 2) 严格核验配方并扣减原料；核验失败绝不扣料并置 review
                val debits = verifiedPiece?.let { verifyBatchMaterials(batch, catalog, lineName) }
                if (debits == null) {
                    review = true
                    appliedCount++
                    continue
                }

                for (debit in debits) {
                    val consumeOutcome = consumeMaterial(
                        debit = debit,
                        startUs = batch.startUs,
                        endUs = batch.endUs,
                        catalog = catalog,
                        sections = workingSections,
                        balances = workingBalances,
                        hasCookingStore = cookingStore != null,
                        cookingState = cookingSnapshot,
                        workingCooking = workingCooking,
                        cookingUnread = cookingUnread,
                        cookingUnresolved = cookingUnresolved,
                        pendingCookingOps = pendingCookingOps,
                        nowMs = nowMs,
                    )
                    workingBalances = consumeOutcome.balances
                    if (consumeOutcome.debitedUnits > 0) {
                        totalDebited[debit.materialId] =
                            (totalDebited[debit.materialId] ?: 0) + consumeOutcome.debitedUnits
                    }
                    if (consumeOutcome.decision == BalanceDecision.REVIEW) {
                        review = true
                    }
                }
                appliedCount++
            }

            finalReview = review
            val nextCursor = SettlementCursor(
                session = cleanSession,
                batches = batches.size,
                endUs = batches.last().endUs,
                review = review,
            )
            workingBalances = workingBalances.withCursor(cleanSource, nextCursor)

            cur.copy(
                sections = workingSections,
                updatedAtMs = nowMs,
                balances = workingBalances,
            )
        }

        validationError?.let { err ->
            return CraftSettlementOutcome(
                totalBatches = batches.size,
                error = err,
            )
        }
        if (persistResult.isFailure) {
            return CraftSettlementOutcome(
                totalBatches = batches.size,
                needsReview = true,
                error = CraftSettlementError.STORAGE_FAILED,
            )
        }

        // 仅在主背包与游标原子写盘成功后提交料理食材仓库变更，避免主存储写保护时产生半边扣减；
        // 若提交期发现并发漂移、扣量不足或落盘失败，必须将 review=true 回写持久化到游标，防止重放静默丢告警。
        if (cookingStore != null && pendingCookingOps.isNotEmpty()) {
            var cookingFailed = false
            val liveCooking = cookingStore.state.value
            val driftedIds = if (cookingSnapshot != null && liveCooking !== cookingSnapshot) {
                pendingCookingOps.mapTo(HashSet()) { it.materialId }.filterTo(HashSet()) { matId ->
                    liveCooking.ingredients[matId] != cookingSnapshot.ingredients[matId] ||
                        liveCooking.unreadLevels[matId] != cookingSnapshot.unreadLevels[matId] ||
                        liveCooking.unresolved.filter { it.materialId.trim() == matId } !=
                        cookingSnapshot.unresolved.filter { it.materialId.trim() == matId }
                }
            } else {
                emptySet()
            }
            if (driftedIds.isNotEmpty()) {
                cookingFailed = true
                Timber.w(
                    "CraftSettlementEngine: concurrent cookingStore drift detected for materials=%s (session=%s)",
                    driftedIds.joinToString(","),
                    cleanSession,
                )
            }

            for (op in pendingCookingOps) {
                if (op.materialId in driftedIds) continue
                when (op) {
                    is CookingMutation.ReplaceUnstarred -> {
                        val res = cookingStore.setIngredientCount(
                            materialId = op.materialId,
                            starLevel = 0,
                            count = op.remainingCount,
                            starred = false,
                        )
                        if (res.isFailure) {
                            cookingFailed = true
                            Timber.w(
                                res.exceptionOrNull(),
                                "CraftSettlementEngine: cookingStore setIngredientCount failed for material=%s (session=%s)",
                                op.materialId,
                                cleanSession,
                            )
                        }
                    }
                    is CookingMutation.ConsumeStar -> {
                        val res = cookingStore.consumeIngredients(
                            mapOf(op.materialId to mapOf(op.starLevel to op.units)),
                        )
                        val deducted = res.getOrNull()?.get(op.materialId) ?: 0
                        if (res.isFailure || deducted != op.units) {
                            cookingFailed = true
                            Timber.w(
                                res.exceptionOrNull(),
                                "CraftSettlementEngine: cookingStore consumeIngredients failed/short for material=%s expected=%d actual=%d (session=%s)",
                                op.materialId,
                                op.units,
                                deducted,
                                cleanSession,
                            )
                        }
                    }
                }
            }

            if (cookingFailed) {
                finalReview = true
                val reviewPersist = backpackStore.mutateAtomic(nowMs = nowMs) { cur ->
                    val existing = cur.balances.applied[cleanSource] ?: return@mutateAtomic cur
                    if (existing.session != cleanSession || existing.review) {
                        cur
                    } else {
                        cur.copy(
                            updatedAtMs = nowMs,
                            balances = cur.balances.withCursor(cleanSource, existing.copy(review = true)),
                        )
                    }
                }
                if (reviewPersist.isFailure) {
                    Timber.w(
                        reviewPersist.exceptionOrNull(),
                        "CraftSettlementEngine: failed to persist review=true on cursor after cookingStore failure (session=%s)",
                        cleanSession,
                    )
                }
            }
        }

        return CraftSettlementOutcome(
            appliedBatches = appliedCount,
            totalBatches = batches.size,
            needsReview = finalReview,
            debitedMaterials = totalDebited,
            producedItems = totalProduced,
            skippedAsReplay = skippedAsReplay,
        )
    }

    private fun verifyPiece(
        itemId: String,
        expectedName: String?,
        catalog: CraftMaterialCatalog,
    ): CraftableFurnitureItem? {
        val piece = catalog.itemById(itemId) ?: return null
        if (!piece.canCraft) return null
        val trimmedExpected = expectedName?.trim().orEmpty()
        if (trimmedExpected.isNotEmpty() && piece.name != trimmedExpected) return null
        return piece
    }

    private data class ProduceResult(
        val decision: BalanceDecision,
        val balances: com.aliothmoon.maafw.backpack.InventoryBalances,
    )

    private fun produceFurniture(
        sections: MutableMap<String, BagSectionState>,
        balances: com.aliothmoon.maafw.backpack.InventoryBalances,
        itemId: String,
        units: Int,
        startUs: Long,
        endUs: Long,
        nowMs: Long,
    ): ProduceResult {
        if (units <= 0) return ProduceResult(BalanceDecision.REVIEW, balances)
        val decision = InventoryBalanceLedger.decideAddition(
            balances = balances,
            itemId = itemId,
            section = BagSectionId.FURNITURE,
            startUs = startUs,
            endUs = endUs,
        )
        if (decision != BalanceDecision.APPLY) {
            return ProduceResult(decision, balances)
        }

        val existingSection = sections[BagSectionId.FURNITURE.key]
        val base = existingSection ?: BagSectionState(
            items = emptyMap(),
            unknown = 0,
            whole = false,
            source = BagSectionState.SOURCE_MANUAL,
            updatedAtMs = nowMs,
        )

        val hadFreshEntry = itemId in base.items
        val freshCount = base.items[itemId]
        val isMinimum: Boolean
        val baseCount: Long
        when {
            hadFreshEntry && freshCount != null -> {
                isMinimum = itemId in base.minimum
                baseCount = freshCount.toLong()
            }
            hadFreshEntry && freshCount == null -> {
                // 曾识别出存在但未看清数量：至少已有 1 件，叠加产出后保留下界标记
                isMinimum = true
                baseCount = 1L
            }
            else -> {
                // 仅当家具页完成过干净整页扫描且未残留 carried 旧数时，基数才确认为 0
                isMinimum = (itemId in base.carried) || !base.isCleanScan
                baseCount = 0L
            }
        }

        val nextCount = baseCount + units.toLong()
        if (nextCount > BackpackInventoryStore.MAX_COUNT.toLong()) {
            return ProduceResult(BalanceDecision.REVIEW, balances)
        }

        val nextItems = LinkedHashMap<String, Int?>(base.items)
        val nextCarried = LinkedHashMap<String, Int?>(base.carried)
        val nextEdited = LinkedHashMap<String, Long>(base.edited)
        val nextMinimum = LinkedHashSet<String>(base.minimum)

        nextItems[itemId] = nextCount.toInt()
        nextCarried.remove(itemId)
        nextEdited[itemId] = nowMs
        if (isMinimum) nextMinimum.add(itemId) else nextMinimum.remove(itemId)

        sections[BagSectionId.FURNITURE.key] = base.copy(
            items = nextItems,
            carried = nextCarried,
            carriedAtMs = if (nextCarried.isEmpty()) null else base.carriedAtMs,
            edited = nextEdited,
            minimum = nextMinimum,
        )
        // 入库属于增量变动：只推进动作时钟上的 adjustedUs，绝不推进 calibratedUs
        val nextBalances = balances.withAdjusted(itemId, listOf(0), endUs)
        return ProduceResult(BalanceDecision.APPLY, nextBalances)
    }

    private sealed interface CookingMutation {
        val materialId: String
        data class ReplaceUnstarred(override val materialId: String, val remainingCount: Int) : CookingMutation
        data class ConsumeStar(override val materialId: String, val starLevel: Int, val units: Int) : CookingMutation
    }

    private data class ConsumeResult(
        val decision: BalanceDecision,
        val balances: com.aliothmoon.maafw.backpack.InventoryBalances,
        val debitedUnits: Int = 0,
    )

    private fun consumeMaterial(
        debit: CraftBatchDebit,
        startUs: Long,
        endUs: Long,
        catalog: CraftMaterialCatalog,
        sections: MutableMap<String, BagSectionState>,
        balances: com.aliothmoon.maafw.backpack.InventoryBalances,
        hasCookingStore: Boolean,
        cookingState: CookingBackpackState?,
        workingCooking: MutableMap<String, MutableList<Int>>,
        cookingUnread: MutableMap<String, MutableSet<Int>>,
        cookingUnresolved: List<com.aliothmoon.maafw.cooking.UnresolvedIngredientStack>,
        pendingCookingOps: MutableList<CookingMutation>,
        nowMs: Long,
    ): ConsumeResult {
        val matId = debit.materialId
        val units = debit.units
        val spec = catalog.materialSpec(matId)
        val isIngredient = spec?.isCookingIngredient == true
        val levelCount = if (isIngredient && spec?.isStarred == true) INVENTORY_MAX_STARS else 1
        val levelsRange = 0 until levelCount

        // 先仅对 calibratedUs 裁决：较新全量校准覆盖本批次 -> COVERED；较新赠礼（adjustedUs）不阻断独立扣减
        val baseDecision = InventoryBalanceLedger.decide(
            calibratedUs = balances.calibratedUs,
            adjustedUs = null,
            itemId = matId,
            levels = levelsRange,
            startUs = startUs,
            endUs = endUs,
        )
        if (baseDecision != BalanceDecision.APPLY) {
            return ConsumeResult(baseDecision, balances)
        }

        val validHeld = debit.held?.takeIf { it in units..BackpackInventoryStore.MAX_COUNT }
        val heldImpossible = debit.held != null && validHeld == null
        // 仅当区间之后既无新校准也无新赠礼/扣减时，才采信工作台制作前读到的总量 held
        val observedHeld = validHeld?.takeIf {
            InventoryBalanceLedger.decide(
                calibratedUs = balances.calibratedUs,
                adjustedUs = balances.adjustedUs,
                itemId = matId,
                levels = levelsRange,
                startUs = startUs,
                endUs = endUs,
            ) == BalanceDecision.APPLY
        }

        var nextBalances = balances
        val appliedLevel: Int
        if (isIngredient && hasCookingStore) {
            if (levelCount == 1 && observedHeld != null) {
                val remaining = observedHeld - units
                workingCooking[matId] = mutableListOf(remaining)
                cookingUnread.remove(matId)
                pendingCookingOps.add(CookingMutation.ReplaceUnstarred(matId, remaining))
                // 观测替换锚定在批次开始时刻 startUs，扣减本身锚定在 endUs
                nextBalances = nextBalances
                    .withCalibrated(matId, listOf(0), startUs)
                    .withAdjusted(matId, listOf(0), endUs)
                appliedLevel = 0
            } else {
                val consumedSlot = consumeCookingIngredient(
                    matId = matId,
                    units = units,
                    levelCount = levelCount,
                    observedHeld = observedHeld,
                    cookingState = cookingState,
                    workingCooking = workingCooking,
                    cookingUnread = cookingUnread,
                    cookingUnresolved = cookingUnresolved,
                    pendingCookingOps = pendingCookingOps,
                ) ?: return ConsumeResult(BalanceDecision.REVIEW, balances)
                appliedLevel = consumedSlot
                nextBalances = nextBalances.withAdjusted(matId, listOf(appliedLevel), endUs)
            }
        } else {
            val sectionId = resolveNonIngredientSection(matId, catalog, sections)
            if (levelCount == 1 && observedHeld != null) {
                val remaining = observedHeld - units
                replaceSectionItemCount(
                    sections = sections,
                    sectionId = sectionId,
                    itemId = matId,
                    remainingCount = remaining,
                    nowMs = nowMs,
                )
                nextBalances = nextBalances
                    .withCalibrated(matId, listOf(0), startUs)
                    .withAdjusted(matId, listOf(0), endUs)
                appliedLevel = 0
            } else {
                val consumed = deductSectionItemCount(
                    sections = sections,
                    sectionId = sectionId,
                    itemId = matId,
                    units = units,
                    nowMs = nowMs,
                )
                if (!consumed) return ConsumeResult(BalanceDecision.REVIEW, balances)
                appliedLevel = 0
                nextBalances = nextBalances.withAdjusted(matId, listOf(appliedLevel), endUs)
            }
        }

        val finalDecision = if (heldImpossible) BalanceDecision.REVIEW else BalanceDecision.APPLY
        return ConsumeResult(finalDecision, nextBalances, debitedUnits = units)
    }

    /**
     * 扣减料理食材仓库中的单种材料（对齐上游 PR #1941 `ingredients.rs::consume`）：
     * - 存在未盘点星级或未识别堆叠时拒绝扣减；
     * - 3 星食材必须仅有一个正星级（唯一可行星级），且若存在 [observedHeld] 必须与该星级数量严格相等，
     *   防止将多星混存或外部新增后的总量错扣到错误星级。
     */
    private fun consumeCookingIngredient(
        matId: String,
        units: Int,
        levelCount: Int,
        observedHeld: Int?,
        cookingState: CookingBackpackState?,
        workingCooking: MutableMap<String, MutableList<Int>>,
        cookingUnread: MutableMap<String, MutableSet<Int>>,
        cookingUnresolved: List<com.aliothmoon.maafw.cooking.UnresolvedIngredientStack>,
        pendingCookingOps: MutableList<CookingMutation>,
    ): Int? {
        if (cookingState == null) return null
        if (!cookingUnread[matId].isNullOrEmpty()) return null
        if (cookingUnresolved.any { it.materialId.trim() == matId }) return null
        val counts = workingCooking[matId] ?: return null
        if (counts.size != levelCount) return null

        val positiveSlots = counts.indices.filter { counts[it] > 0 }
        if (positiveSlots.size != 1) return null
        val slot = positiveSlots.single()
        val available = counts[slot]
        if (observedHeld != null && observedHeld != available) return null
        if (available < units) return null

        counts[slot] = available - units
        val starLevel = if (levelCount == 1) 0 else (slot + 1)
        pendingCookingOps.add(CookingMutation.ConsumeStar(matId, starLevel, units))
        return slot
    }

    private fun resolveNonIngredientSection(
        matId: String,
        catalog: CraftMaterialCatalog,
        sections: Map<String, BagSectionState>,
    ): BagSectionId {
        val preferred = when (catalog.materialShelf(matId)) {
            MaterialShelf.CREATURES -> BagSectionId.CREATURES
            else -> BagSectionId.PLANTING
        }
        if (sections[preferred.key]?.items?.containsKey(matId) == true) return preferred
        for (sectionId in BagSectionId.entries) {
            if (sections[sectionId.key]?.items?.containsKey(matId) == true) return sectionId
        }
        return preferred
    }

    private fun replaceSectionItemCount(
        sections: MutableMap<String, BagSectionState>,
        sectionId: BagSectionId,
        itemId: String,
        remainingCount: Int,
        nowMs: Long,
    ) {
        val base = sections[sectionId.key] ?: BagSectionState(
            items = emptyMap(),
            unknown = 0,
            whole = false,
            source = BagSectionState.SOURCE_MANUAL,
            updatedAtMs = nowMs,
        )
        val nextItems = LinkedHashMap<String, Int?>(base.items)
        val nextCarried = LinkedHashMap<String, Int?>(base.carried)
        val nextEdited = LinkedHashMap<String, Long>(base.edited)
        val nextMinimum = LinkedHashSet<String>(base.minimum)

        if (remainingCount > 0) {
            nextItems[itemId] = remainingCount.coerceAtMost(BackpackInventoryStore.MAX_COUNT)
        } else {
            nextItems.remove(itemId)
        }
        nextCarried.remove(itemId)
        nextMinimum.remove(itemId)
        nextEdited[itemId] = nowMs

        sections[sectionId.key] = base.copy(
            items = nextItems,
            carried = nextCarried,
            carriedAtMs = if (nextCarried.isEmpty()) null else base.carriedAtMs,
            edited = nextEdited,
            minimum = nextMinimum,
        )
    }

    private fun deductSectionItemCount(
        sections: MutableMap<String, BagSectionState>,
        sectionId: BagSectionId,
        itemId: String,
        units: Int,
        nowMs: Long,
    ): Boolean {
        val base = sections[sectionId.key] ?: return false
        if (itemId in base.minimum) return false
        val current = base.items[itemId] ?: return false
        if (current < units) return false

        val nextItems = LinkedHashMap<String, Int?>(base.items)
        val nextEdited = LinkedHashMap<String, Long>(base.edited)
        val remaining = current - units
        if (remaining > 0) {
            nextItems[itemId] = remaining
        } else {
            nextItems.remove(itemId)
        }
        nextEdited[itemId] = nowMs

        sections[sectionId.key] = base.copy(
            items = nextItems,
            edited = nextEdited,
        )
        return true
    }
}
