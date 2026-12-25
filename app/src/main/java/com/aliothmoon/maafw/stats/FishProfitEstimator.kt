package com.aliothmoon.maafw.stats

import android.content.Context
import java.io.File
import java.text.NumberFormat
import java.util.Locale
import kotlin.math.roundToLong
import kotlinx.serialization.Serializable
import timber.log.Timber

/** 离线纯数值鱼价数据资产路径（来源 loomix.fun，CC BY-NC-SA 4.0，仅含数值回收价与入锅标记）。 */
const val FISH_PRICES_ASSET_PATH = "data/fish_prices.json"

@Serializable
data class FishPriceEntry(
    val name: String,
    val rarity: String,
    val prices: List<Int>,
    val canSoup: Boolean = false,
) {
    val isValid: Boolean
        get() = name.isNotBlank() && prices.size == 3 && prices.all { it > 0 }

    val star1Price: Int get() = prices.getOrElse(0) { 0 }
    val star2Price: Int get() = prices.getOrElse(1) { 0 }
    val star3Price: Int get() = prices.getOrElse(2) { 0 }
}

@Serializable
data class FishPriceCatalogFile(
    val schemaVersion: Int = 1,
    val datasetVersion: String = "",
    val gameVersion: String = "",
    val currencyId: Int = 200002,
    val source: String = "loomix.fun",
    val license: String = "CC BY-NC-SA 4.0",
    val aliases: Map<String, String> = emptyMap(),
    val items: List<FishPriceEntry> = emptyList(),
)

/**
 * 1/2/3 星级分布权重（用于离线加权或均权估算，不代表游戏实际结算分布）。
 * 归一化时自动防御全零/负权重，回退至 [DEFAULT]。
 */
@Serializable
data class StarWeights(
    val star1: Int = 65,
    val star2: Int = 30,
    val star3: Int = 5,
) {
    fun expectedUnitPrice(prices: List<Int>): Double {
        if (prices.size < 3) return 0.0
        val w1 = star1.coerceAtLeast(0).toDouble()
        val w2 = star2.coerceAtLeast(0).toDouble()
        val w3 = star3.coerceAtLeast(0).toDouble()
        val sum = w1 + w2 + w3
        if (sum <= 0.0) {
            return (prices[0] * 65.0 + prices[1] * 30.0 + prices[2] * 5.0) / 100.0
        }
        return (prices[0] * w1 + prices[1] * w2 + prices[2] * w3) / sum
    }

    companion object {
        /** 默认星级加权（65% 1★ / 30% 2★ / 5% 3★）。 */
        val DEFAULT = StarWeights(star1 = 65, star2 = 30, star3 = 5)

        /** 1/2/3 星均权估算（33.3% / 33.3% / 33.3%）。 */
        val EQUAL = StarWeights(star1 = 1, star2 = 1, star3 = 1)

        /** 1 星保底保守估算（100% 1★）。 */
        val CONSERVATIVE = StarWeights(star1 = 100, star2 = 0, star3 = 0)

        /** 偏高星分布估算（50% 1★ / 35% 2★ / 15% 3★）。 */
        val HIGH_STAR = StarWeights(star1 = 50, star2 = 35, star3 = 15)
    }
}

/** 时鱼汤烹饪熟练度倍率档位（对应成菜回收价相对双鱼原料价之和的倍率）。 */
@Serializable
enum class SoupProficiencyTier(val wire: String, val multiplier: Double) {
    BEGINNER("beginner", 1.0),
    PROFICIENT("proficient", 1.1),
    SKILLED("skilled", 1.15),
    PERFECT("perfect", 1.2);
}

/** 时鱼汤入锅鱼种范围策略。 */
@Serializable
enum class SoupScope(val wire: String) {
    /** 默认仅将普通品质且可入锅的鱼投入时鱼汤，金/紫品质保持直卖口径。 */
    NORMAL_ONLY("normal_only"),

    /** 全部具备时鱼汤标记（canSoup=true）的常规鱼均参与两两成锅测算。 */
    ALL_ELIGIBLE("all_eligible");
}

/** 焕彩鱼获在收益测算中的处理口径。 */
@Serializable
enum class RadiantPolicy(val wire: String) {
    /** 默认保留收藏，不计入碎钱变现。 */
    KEEP("keep"),

    /** 按 3 星回收价估算直卖，且不投入煮汤。 */
    SELL_STAR3("sell_star3");
}

@Serializable
data class FishProfitOptions(
    val starWeights: StarWeights = StarWeights.DEFAULT,
    val soupTier: SoupProficiencyTier = SoupProficiencyTier.PROFICIENT,
    val customSoupMultiplier: Double? = null,
    val soupScope: SoupScope = SoupScope.NORMAL_ONLY,
    val radiantPolicy: RadiantPolicy = RadiantPolicy.KEEP,
) {
    val effectiveSoupMultiplier: Double
        get() = customSoupMultiplier
            ?.takeIf(Double::isFinite)
            ?.coerceIn(1.0, 5.0)
            ?: soupTier.multiplier

    companion object {
        val DEFAULT = FishProfitOptions()
    }
}

/**
 * 渔获估算收益快照（碎钱）。
 *
 * 严格保持估算免责语义（[isEstimateOnly] 恒为 `true`）：
 * - 未识别、无价占位与扩展未收录鱼种绝不以 0 碎钱伪造单价，全部显式归入 [unpricedCount]；
 * - 严格满足不变量 `pricedCount + unpricedCount + excludedRadiantCount == totalCatches`。
 */
@Serializable
data class FishProfitEstimate(
    val estimatedCoins: Long = 0L,
    val directSellCoins: Long = 0L,
    val minCoins: Long = 0L,
    val maxCoins: Long = 0L,
    val soupStrategyCoins: Long = 0L,
    val soupBonusCoins: Long = 0L,
    val soupPotCount: Int = 0,
    val soupCookedFishCount: Int = 0,
    val pricedCount: Int = 0,
    val unpricedCount: Int = 0,
    val soupEligibleCount: Int = 0,
    val excludedRadiantCount: Int = 0,
    val radiantSoldCount: Int = 0,
    val totalCatches: Int = 0,
    val isEstimateOnly: Boolean = true,
    val datasetVersion: String = "",
    /** #1147 按鱼种归因的时鱼汤净增益（碎钱），仅记录实际入锅且产生正增益的鱼种。 */
    val soupNetGainBySpecies: Map<String, Long> = emptyMap(),
) {
    val hasPricedData: Boolean get() = pricedCount > 0
    val hasUnpricedData: Boolean get() = unpricedCount > 0

    companion object {
        val EMPTY = FishProfitEstimate()
    }
}

/** 面向通知推送与外部模块的组合只读视图：六项渔获小结 + 对应合规收益估算。 */
@Serializable
data class FishingSummaryWithProfit(
    val summary: FishingSummarySnapshot = FishingSummarySnapshot.EMPTY,
    val profit: FishProfitEstimate = FishProfitEstimate.EMPTY,
)

/**
 * 合规渔获收益测算引擎（纯 Kotlin）。
 *
 * 仅消费 [FISH_PRICES_ASSET_PATH] 中的纯数值回收价与时鱼汤标记，
 * 支持单条鱼、单场、单日、筛选快照及 [FishingSummarySnapshot] 汇总估算。
 */
class FishProfitEstimator private constructor(
    val datasetVersion: String,
    val gameVersion: String,
    val source: String,
    val license: String,
    private val entriesByName: Map<String, FishPriceEntry>,
    private val aliases: Map<String, String>,
) {
    val catalogSize: Int get() = entriesByName.size
    val soupEligibleCatalogSize: Int get() = entriesByName.values.count { it.canSoup }

    /**
     * 按原始或归一化鱼名查找纯数值定价条目；支持繁简字、OCR 错别字与配置别名映射。
     * 无价占位、扩展未收录与空白鱼名返回 `null`。
     */
    fun lookupPrice(fishName: String?): FishPriceEntry? {
        val raw = fishName?.trim().orEmpty()
        if (raw.isEmpty()) return null

        val directAlias = aliases[raw]
        if (directAlias != null) {
            entriesByName[directAlias]?.let { return it }
        }
        entriesByName[raw]?.let { return it }

        val normalized = FishRarityCatalog.normalizeFishName(raw)
        if (normalized.isEmpty()) return null
        val mapped = aliases[normalized] ?: normalized
        return entriesByName[mapped]
    }

    /** 估算单条或同种多条渔获的碎钱收益。 */
    fun estimateSingleFish(
        fishName: String?,
        quantity: Int = 1,
        radiantQuantity: Int = 0,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishProfitEstimate {
        val safeQty = quantity.coerceAtLeast(0)
        if (safeQty == 0) {
            return FishProfitEstimate.EMPTY.copy(datasetVersion = datasetVersion)
        }
        val safeRadiant = radiantQuantity.coerceIn(0, safeQty)
        val rawName = fishName?.trim().orEmpty()
        if (rawName.isEmpty()) {
            val excluded = if (options.radiantPolicy == RadiantPolicy.KEEP) safeRadiant else 0
            val unpriced = safeQty - excluded
            return FishProfitEstimate(
                pricedCount = 0,
                unpricedCount = unpriced,
                excludedRadiantCount = excluded,
                totalCatches = safeQty,
                isEstimateOnly = true,
                datasetVersion = datasetVersion,
            )
        }
        val radiantMap = if (safeRadiant > 0) mapOf(rawName to safeRadiant) else emptyMap()
        return estimateCounts(
            fishCounts = mapOf(rawName to safeQty),
            radiantFishCounts = radiantMap,
            totalCatches = safeQty,
            totalRadiantCatches = safeRadiant,
            options = options,
        )
    }

    /** 基于鱼种计数映射估算碎钱收益，自动处理焕彩策略、时鱼汤高价优先配对与无价兜底。 */
    fun estimateCounts(
        fishCounts: Map<String, Int>,
        radiantFishCounts: Map<String, Int> = emptyMap(),
        totalCatches: Int? = null,
        totalRadiantCatches: Int? = null,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishProfitEstimate {
        val normalizedCounts = LinkedHashMap<String, Int>()
        val normalizedRadiants = LinkedHashMap<String, Int>()
        for ((rawName, qty) in fishCounts) {
            if (qty <= 0) continue
            val key = canonicalCountKey(rawName)
            if (key.isEmpty()) continue
            normalizedCounts[key] = (normalizedCounts[key] ?: 0) + qty
        }
        for ((rawName, rqty) in radiantFishCounts) {
            if (rqty <= 0) continue
            val key = canonicalCountKey(rawName)
            if (key.isEmpty()) continue
            normalizedRadiants[key] = (normalizedRadiants[key] ?: 0) + rqty
        }

        val namedTotal = normalizedCounts.values.sum()
        val effectiveTotal = maxOf(totalCatches?.coerceAtLeast(0) ?: namedTotal, namedTotal)
        if (effectiveTotal == 0) {
            return FishProfitEstimate.EMPTY.copy(datasetVersion = datasetVersion)
        }

        var pricedCount = 0
        var unpricedCount = 0
        var soupEligibleCount = 0
        var excludedRadiantCount = 0
        var radiantSoldCount = 0
        var directExpectedSum = 0.0
        var minSum = 0L
        var maxSum = 0L
        var namedRadiantClamped = 0

        // 记录按策略可投入时鱼汤的鱼桶（鱼名 + 期望单价 + 数量），后续降序取高价鱼两两配对
        val soupBuckets = ArrayList<Triple<String, Double, Int>>()

        for ((name, qty) in normalizedCounts) {
            val radiantQty = (normalizedRadiants[name] ?: 0).coerceIn(0, qty)
            namedRadiantClamped += radiantQty
            val regularQty = qty - radiantQty
            val priceEntry = lookupPrice(name)

            if (priceEntry == null) {
                if (options.radiantPolicy == RadiantPolicy.KEEP) {
                    excludedRadiantCount += radiantQty
                    unpricedCount += regularQty
                } else {
                    unpricedCount += qty
                }
                continue
            }

            if (radiantQty > 0) {
                when (options.radiantPolicy) {
                    RadiantPolicy.KEEP -> excludedRadiantCount += radiantQty
                    RadiantPolicy.SELL_STAR3 -> {
                        val star3 = priceEntry.star3Price.toLong()
                        radiantSoldCount += radiantQty
                        pricedCount += radiantQty
                        directExpectedSum += star3 * radiantQty
                        minSum += star3 * radiantQty
                        maxSum += star3 * radiantQty
                    }
                }
            }

            if (regularQty > 0) {
                val expectedUnit = options.starWeights.expectedUnitPrice(priceEntry.prices)
                pricedCount += regularQty
                directExpectedSum += expectedUnit * regularQty
                minSum += priceEntry.star1Price.toLong() * regularQty
                maxSum += priceEntry.star3Price.toLong() * regularQty

                if (priceEntry.canSoup) {
                    soupEligibleCount += regularQty
                    val inSoupScope = options.soupScope == SoupScope.ALL_ELIGIBLE ||
                        priceEntry.rarity.equals("normal", ignoreCase = true)
                    if (inSoupScope) {
                        soupBuckets.add(Triple(priceEntry.name, expectedUnit, regularQty))
                    }
                }
            }
        }

        // 未识别鱼获处理：优先区分其中可能存在的未识别焕彩，维持总条数守恒
        val unidentified = (effectiveTotal - namedTotal).coerceAtLeast(0)
        if (unidentified > 0) {
            val safeTotalRadiant = (totalRadiantCatches ?: namedRadiantClamped).coerceAtLeast(namedRadiantClamped)
            val unnamedRadiant = (safeTotalRadiant - namedRadiantClamped).coerceAtMost(unidentified)
            if (options.radiantPolicy == RadiantPolicy.KEEP) {
                excludedRadiantCount += unnamedRadiant
                unpricedCount += (unidentified - unnamedRadiant)
            } else {
                unpricedCount += unidentified
            }
        }

        // 时鱼汤两两配对：按期望单价降序投入成锅，奇数落单时自动保留最低价 1 条直卖
        val totalSoupPool = soupBuckets.sumOf { it.third }
        val soupPotCount = totalSoupPool / 2
        val cookedFishCount = soupPotCount * 2
        val bonusRate = (options.effectiveSoupMultiplier - 1.0).coerceAtLeast(0.0)
        var cookedBaseSum = 0.0
        val soupNetGainBySpecies = LinkedHashMap<String, Long>()
        if (cookedFishCount > 0) {
            soupBuckets.sortByDescending { it.second }
            var remainingToCook = cookedFishCount
            for ((speciesName, unitPrice, count) in soupBuckets) {
                if (remainingToCook <= 0) break
                val take = minOf(count, remainingToCook)
                val baseForSpecies = unitPrice * take
                cookedBaseSum += baseForSpecies
                val speciesGain = (baseForSpecies * bonusRate).roundToLong().coerceAtLeast(0L)
                if (speciesGain > 0L) {
                    soupNetGainBySpecies[speciesName] = (soupNetGainBySpecies[speciesName] ?: 0L) + speciesGain
                }
                remainingToCook -= take
            }
        }

        val soupBonusRaw = cookedBaseSum * bonusRate
        val directCoins = directExpectedSum.roundToLong().coerceAtLeast(0L)
        val soupStrategyCoins = (directExpectedSum + soupBonusRaw).roundToLong().coerceAtLeast(directCoins)
        val soupBonusCoins = (soupStrategyCoins - directCoins).coerceAtLeast(0L)

        return FishProfitEstimate(
            estimatedCoins = soupStrategyCoins,
            directSellCoins = directCoins,
            minCoins = minSum.coerceAtLeast(0L),
            maxCoins = maxSum.coerceAtLeast(0L),
            soupStrategyCoins = soupStrategyCoins,
            soupBonusCoins = soupBonusCoins,
            soupPotCount = soupPotCount,
            soupCookedFishCount = cookedFishCount,
            pricedCount = pricedCount,
            unpricedCount = unpricedCount,
            soupEligibleCount = soupEligibleCount,
            excludedRadiantCount = excludedRadiantCount,
            radiantSoldCount = radiantSoldCount,
            totalCatches = effectiveTotal,
            isEstimateOnly = true,
            datasetVersion = datasetVersion,
            soupNetGainBySpecies = soupNetGainBySpecies,
        )
    }

    fun estimateSession(
        session: FishingSessionRecord,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishProfitEstimate {
        val clean = FishingStatsAggregator.sanitizeSession(session)
        return estimateCounts(
            fishCounts = clean.fishCounts,
            radiantFishCounts = clean.radiantFishCounts,
            totalCatches = clean.catches,
            totalRadiantCatches = clean.radiantCatches,
            options = options,
        )
    }

    fun estimateSessions(
        sessions: List<FishingSessionRecord>,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishProfitEstimate {
        if (sessions.isEmpty()) return FishProfitEstimate.EMPTY.copy(datasetVersion = datasetVersion)
        val summary = FishingStatsAggregator.summarizeSessions(sessions)
        return estimateSummary(summary, options)
    }

    fun estimateDay(
        day: FishingDaySummary,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishProfitEstimate = estimateCounts(
        fishCounts = day.fishCounts,
        radiantFishCounts = day.radiantFishCounts,
        totalCatches = day.catches,
        totalRadiantCatches = day.radiantCatches,
        options = options,
    )

    fun estimateSnapshot(
        snapshot: FishingLedgerSnapshot,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishProfitEstimate {
        if (snapshot.totalCatches == 0 && snapshot.totalSessions == 0) {
            return FishProfitEstimate.EMPTY.copy(datasetVersion = datasetVersion)
        }
        val fishCounts = LinkedHashMap<String, Int>()
        val radiantCounts = LinkedHashMap<String, Int>()
        for (item in snapshot.speciesBreakdown) {
            if (item.count > 0) {
                fishCounts[item.name] = (fishCounts[item.name] ?: 0) + item.count
            }
            if (item.radiantCount > 0) {
                radiantCounts[item.name] = (radiantCounts[item.name] ?: 0) + item.radiantCount
            }
        }
        return estimateCounts(
            fishCounts = fishCounts,
            radiantFishCounts = radiantCounts,
            totalCatches = snapshot.totalCatches,
            totalRadiantCatches = snapshot.radiantCatches,
            options = options,
        )
    }

    fun estimateSummary(
        summary: FishingSummarySnapshot,
        options: FishProfitOptions = FishProfitOptions.DEFAULT,
    ): FishProfitEstimate = estimateCounts(
        fishCounts = summary.fishCounts,
        radiantFishCounts = summary.radiantFishCounts,
        totalCatches = summary.catches,
        totalRadiantCatches = summary.radiantCatches,
        options = options,
    )

    private fun canonicalCountKey(rawName: String): String {
        val trimmed = rawName.trim()
        if (trimmed.isEmpty()) return ""
        val normalized = FishRarityCatalog.canonicalDisplayName(trimmed)
        return normalized.ifEmpty { trimmed }
    }

    companion object {
        val EMPTY = FishProfitEstimator(
            datasetVersion = "",
            gameVersion = "",
            source = "loomix.fun",
            license = "CC BY-NC-SA 4.0",
            entriesByName = emptyMap(),
            aliases = emptyMap(),
        )

        @Volatile
        private var cachedAssetEstimator: FishProfitEstimator? = null

        /** 纯内存读取已缓存测算器；未加载时返回 [EMPTY]，不触发任何资产 I/O（供 Compose 首帧零阻塞占位）。 */
        fun cachedOrEmpty(): FishProfitEstimator = cachedAssetEstimator ?: EMPTY

        /** 从纯 JSON 文本构造测算器，用于离线单测与资产加载核心路径。 */
        fun fromJson(rawJson: String): FishProfitEstimator {
            if (rawJson.isBlank()) return EMPTY
            val parsed = FishingStatsJson.decodeFromString(FishPriceCatalogFile.serializer(), rawJson)
            val entryMap = LinkedHashMap<String, FishPriceEntry>(parsed.items.size)
            for (item in parsed.items) {
                if (!item.isValid) continue
                val key = FishRarityCatalog.canonicalDisplayName(item.name).ifEmpty { item.name.trim() }
                entryMap[key] = item.copy(name = key)
            }
            val aliasMap = LinkedHashMap<String, String>(parsed.aliases.size)
            for ((alias, target) in parsed.aliases) {
                val cleanAlias = alias.trim()
                val cleanTarget = FishRarityCatalog.canonicalDisplayName(target).ifEmpty { target.trim() }
                if (cleanAlias.isNotEmpty() && cleanTarget.isNotEmpty()) {
                    aliasMap[cleanAlias] = cleanTarget
                }
            }
            return FishProfitEstimator(
                datasetVersion = parsed.datasetVersion,
                gameVersion = parsed.gameVersion,
                source = parsed.source,
                license = parsed.license,
                entriesByName = entryMap,
                aliases = aliasMap,
            )
        }

        /** 从本地磁盘 JSON 文件加载测算器（适用于 JVM 单元测试校验真实资产文件）。 */
        fun fromFile(file: File): FishProfitEstimator {
            if (!file.isFile) return EMPTY
            return fromJson(file.readText(Charsets.UTF_8))
        }

        /** 从 Android APK 内置资产加载并按进程级缓存测算器；读取失败时安全降级为 [EMPTY]。 */
        fun fromAssets(
            context: Context,
            assetPath: String = FISH_PRICES_ASSET_PATH,
        ): FishProfitEstimator {
            if (assetPath == FISH_PRICES_ASSET_PATH) {
                cachedAssetEstimator?.let { return it }
            }
            val loaded = runCatching {
                context.applicationContext.assets.open(assetPath).bufferedReader(Charsets.UTF_8).use { reader ->
                    fromJson(reader.readText())
                }
            }.onFailure { err ->
                Timber.w(err, "Failed to load fish price asset %s", assetPath)
            }.getOrDefault(EMPTY)
            if (assetPath == FISH_PRICES_ASSET_PATH && loaded.catalogSize > 0) {
                cachedAssetEstimator = loaded
            }
            return loaded
        }

        /** 格式化碎钱数值（纯 ASCII 千分位，如 `12345` -> `"12,345"`），避免各处重复格式化逻辑。 */
        fun formatCoins(coins: Long): String {
            val safe = coins.coerceAtLeast(0L)
            return NumberFormat.getIntegerInstance(Locale.US).format(safe)
        }

        /** 格式化碎钱下限–上限参考区间（如 `"1,200 - 1,560"`）。 */
        fun formatCoinsRange(minCoins: Long, maxCoins: Long): String {
            val low = minCoins.coerceAtLeast(0L)
            val high = maxOf(low, maxCoins.coerceAtLeast(0L))
            return "${formatCoins(low)} - ${formatCoins(high)}"
        }

        internal fun clearAssetCacheForTest() {
            cachedAssetEstimator = null
        }
    }
}
