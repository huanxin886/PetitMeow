package com.aliothmoon.maafw.crop

import java.time.Instant
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlin.math.roundToInt

/** 今日菜市刷新档期（每日服务器时间 12:00 / 20:00 刷新）。 */
enum class CropMarketSession {
    /** 12:00–20:00 午间行情窗口。 */
    NOON,
    /** 20:00–次日 12:00 晚间行情窗口。 */
    EVENING,
}

/** 菜市实时刷新窗口与倒计时快照。 */
data class CropMarketWindowInfo(
    val session: CropMarketSession,
    /** 窗口规范键：`YYYY-MM-DD#12` 或 `YYYY-MM-DD#20`（与聚合站 `AggregatorClock` 一致）。 */
    val windowKey: String,
    val windowStartMs: Long,
    val nextResetMs: Long,
    /** 下次刷价的服务器整点小时（12 或 20）。 */
    val nextResetHour: Int,
    val remainingMs: Long,
    val utcOffsetHours: Int,
)

/** 菜市出货策略建议枚举（交由 UI 层按三语字符串资源渲染，引擎零硬编码中文）。 */
enum class MarketAdviceKind {
    EMPTY,
    DAILY_LIMIT_REACHED,
    OFF_PERIOD,
    HIGH_FRIEND,
    HIGH_OWN,
    MID,
    LOW,
}

/** 建议横幅语义色调。 */
enum class MarketAdviceTone {
    SUCCESS,
    WARNING,
    INFO,
}

/** 单种作物菜市出货试算输入参数。 */
data class CropMarketPlanInput(
    val crop: CropDef,
    val quantity: Int,
    val isCurrentPeriod: Boolean = true,
    val ownPricePct: Int = 135,
    val friendPricePct: Int = 240,
    val dailyUsedSoFar: Int = 0,
    val useKingUnit: Boolean = false,
)

/** 单种作物菜市出货分配与收益评估结果（对齐上游 `cropMarket.ts::MarketPlanResult`）。 */
data class CropMarketPlanResult(
    val crop: CropDef,
    val unitBasePrice: Int,
    val ownUnitPrice: Int,
    val friendUnitPrice: Int,
    val sellOwnCount: Int,
    val sellFriendCount: Int,
    val remainingCount: Int,
    val totalRevenue: Int,
    val ownOnlyRevenue: Int,
    val friendExtraGain: Int,
    /** 非当期 5 折造成的直接亏损额（当期时为 0）。 */
    val nonCurrentLoss: Int,
    val adviceKind: MarketAdviceKind,
    val adviceTone: MarketAdviceTone,
    val ownPricePct: Int,
    val friendPricePct: Int,
    val dailyRemainingBeforeSale: Int,
)

/** 多作物每日 200 上限利润最大化分配的单条待售报价。 */
data class CropMarketStockOffer(
    val crop: CropDef,
    val quantity: Int,
    val ownPricePct: Int,
    val friendPricePct: Int,
    val isCurrentPeriod: Boolean = true,
    val useKingUnit: Boolean = false,
)

/** 多作物最优出货方案中单个作物的分配行。 */
data class CropMarketBatchLine(
    val crop: CropDef,
    val sellOwnCount: Int,
    val sellFriendCount: Int,
    val remainingCount: Int,
    val ownUnitPrice: Int,
    val friendUnitPrice: Int,
    val revenue: Int,
    val nonCurrentLoss: Int,
    val isCurrentPeriod: Boolean,
)

/** 多作物每日 200 上限全局利润最大化分配汇总结果。 */
data class CropMarketBatchPlanResult(
    val lines: List<CropMarketBatchLine>,
    val totalSoldCount: Int,
    val remainingDailyQuota: Int,
    val totalRevenue: Int,
    val totalNonCurrentLoss: Int,
)

/**
 * 今日菜市行情引擎（核验自客户端官方配置表 `BCropTradingCfg` / `BCropTradingLimitCfg` / `BCropTradingNumCfg`）：
 * - 每日 12:00 / 20:00 服务器时间刷新窗口与倒计时；
 * - 单作物本星（上限 50）与好友/星空街市（上限 50）出货分配、每日总量 200 限制与非当期 5 折亏损警告；
 * - 多作物联合每日 200 上限利润最大化贪心精确分配。
 */
object CropMarketCalculator {

    const val DAILY_TOTAL_LIMIT: Int = 200
    const val OWN_PER_CROP_LIMIT: Int = 50
    const val FRIEND_PER_CROP_LIMIT: Int = 50
    const val NON_CURRENT_PERIOD_DISCOUNT_PCT: Int = 50
    const val PROFIT_HIGHLIGHT_PCT: Int = 200
    const val MID_PROFIT_PCT: Int = 150
    const val MIN_PRICE_PCT: Int = 100
    const val MAX_PRICE_PCT: Int = 300
    const val PRICE_STEP_PCT: Int = 5
    const val NOON_RESET_HOUR: Int = 12
    const val EVENING_RESET_HOUR: Int = 20
    const val DEFAULT_CN_UTC_OFFSET_HOURS: Int = 8

    private const val HOUR_MS: Long = 3_600_000L
    private const val DAY_MS: Long = 86_400_000L
    private val WINDOW_KEY_FORMATTER: DateTimeFormatter =
        DateTimeFormatter.ofPattern("yyyy-MM-dd'#'HH", Locale.US)

    /**
     * 按服务器时区偏移（默认 UTC+8）计算当前 12:00 / 20:00 菜市刷新窗口与距离下次刷价的倒计时。
     * 采用纯整数欧几里得除法，与 `AggregatorClock` 口径完全一致。
     */
    fun evaluateMarketWindow(
        nowMs: Long,
        utcOffsetHours: Int = DEFAULT_CN_UTC_OFFSET_HOURS,
    ): CropMarketWindowInfo {
        val safeOffset = utcOffsetHours.coerceIn(-12, 14)
        val offsetMs = safeOffset.toLong() * HOUR_MS
        val localMs = nowMs + offsetMs
        val dayStartLocal = Math.floorDiv(localMs, DAY_MS) * DAY_MS
        val localHour = Math.floorMod(localMs, DAY_MS) / HOUR_MS

        val session: CropMarketSession
        val windowStartLocal: Long
        val nextResetLocal: Long
        val nextResetHour: Int
        when {
            localHour in NOON_RESET_HOUR.toLong()..<EVENING_RESET_HOUR.toLong() -> {
                session = CropMarketSession.NOON
                windowStartLocal = dayStartLocal + NOON_RESET_HOUR.toLong() * HOUR_MS
                nextResetLocal = dayStartLocal + EVENING_RESET_HOUR.toLong() * HOUR_MS
                nextResetHour = EVENING_RESET_HOUR
            }
            localHour >= EVENING_RESET_HOUR.toLong() -> {
                session = CropMarketSession.EVENING
                windowStartLocal = dayStartLocal + EVENING_RESET_HOUR.toLong() * HOUR_MS
                nextResetLocal = dayStartLocal + DAY_MS + NOON_RESET_HOUR.toLong() * HOUR_MS
                nextResetHour = NOON_RESET_HOUR
            }
            else -> {
                session = CropMarketSession.EVENING
                windowStartLocal = dayStartLocal - DAY_MS + EVENING_RESET_HOUR.toLong() * HOUR_MS
                nextResetLocal = dayStartLocal + NOON_RESET_HOUR.toLong() * HOUR_MS
                nextResetHour = NOON_RESET_HOUR
            }
        }

        val windowStartMs = windowStartLocal - offsetMs
        val nextResetMs = nextResetLocal - offsetMs
        val remainingMs = (nextResetMs - nowMs).coerceAtLeast(0L)
        val zoneOffset = ZoneOffset.ofHours(safeOffset)
        val windowKey = WINDOW_KEY_FORMATTER.format(Instant.ofEpochMilli(windowStartMs).atOffset(zoneOffset))

        return CropMarketWindowInfo(
            session = session,
            windowKey = windowKey,
            windowStartMs = windowStartMs,
            nextResetMs = nextResetMs,
            nextResetHour = nextResetHour,
            remainingMs = remainingMs,
            utcOffsetHours = safeOffset,
        )
    }

    /** 将剩余毫秒格式化为 `HH:mm:ss`（向上取整至秒，零时显示 `00:00:00`）。 */
    fun formatCountdownHms(remainingMs: Long): String {
        val totalSeconds = ((remainingMs.coerceAtLeast(0L) + 999L) / 1_000L)
        val h = totalSeconds / 3600L
        val m = (totalSeconds % 3600L) / 60L
        val s = totalSeconds % 60L
        return String.format(Locale.US, "%02d:%02d:%02d", h, m, s)
    }

    /**
     * 计算单种作物在本星与好友/星空街市的最优出货分配
     * （严格遵守本星 50 / 好友星 50 / 每日总量 200 / 非当期 5 折规则，对齐 `cropMarket.ts`）。
     */
    fun evaluateCropMarketPlan(input: CropMarketPlanInput): CropMarketPlanResult {
        val qty = input.quantity.coerceAtLeast(0)
        val dailyUsed = input.dailyUsedSoFar.coerceIn(0, DAILY_TOTAL_LIMIT)
        val dailyRemain = (DAILY_TOTAL_LIMIT - dailyUsed).coerceAtLeast(0)
        val ownPct = input.ownPricePct.coerceIn(MIN_PRICE_PCT, MAX_PRICE_PCT)
        val friendPct = input.friendPricePct.coerceIn(MIN_PRICE_PCT, MAX_PRICE_PCT)
        val unitBasePrice = if (input.useKingUnit) input.crop.kingPrice else input.crop.basePrice
        val periodFactor = if (input.isCurrentPeriod) 1.0 else NON_CURRENT_PERIOD_DISCOUNT_PCT / 100.0

        val fullOwnUnitPrice = (unitBasePrice * (ownPct / 100.0)).roundToInt()
        val fullFriendUnitPrice = (unitBasePrice * (friendPct / 100.0)).roundToInt()
        val ownUnitPrice = (unitBasePrice * (ownPct / 100.0) * periodFactor).roundToInt()
        val friendUnitPrice = (unitBasePrice * (friendPct / 100.0) * periodFactor).roundToInt()

        var sellOwnCount: Int
        var sellFriendCount: Int
        var left = minOf(qty, dailyRemain)

        if (friendPct > ownPct) {
            sellFriendCount = minOf(left, FRIEND_PER_CROP_LIMIT)
            left -= sellFriendCount
            sellOwnCount = minOf(left, OWN_PER_CROP_LIMIT)
        } else {
            sellOwnCount = minOf(left, OWN_PER_CROP_LIMIT)
            left -= sellOwnCount
            sellFriendCount = minOf(left, FRIEND_PER_CROP_LIMIT)
        }

        val totalRevenue = sellOwnCount * ownUnitPrice + sellFriendCount * friendUnitPrice
        val ownOnlyCount = minOf(qty, dailyRemain, OWN_PER_CROP_LIMIT)
        val ownOnlyRevenue = ownOnlyCount * ownUnitPrice
        val friendExtraGain = (totalRevenue - ownOnlyRevenue).coerceAtLeast(0)
        val fullPeriodRevenue = sellOwnCount * fullOwnUnitPrice + sellFriendCount * fullFriendUnitPrice
        val nonCurrentLoss = if (input.isCurrentPeriod) 0 else (fullPeriodRevenue - totalRevenue).coerceAtLeast(0)
        val remainingCount = (qty - sellOwnCount - sellFriendCount).coerceAtLeast(0)

        val peakPct = maxOf(ownPct, friendPct)
        val (adviceKind, adviceTone) = when {
            qty == 0 -> MarketAdviceKind.EMPTY to MarketAdviceTone.INFO
            dailyRemain == 0 -> MarketAdviceKind.DAILY_LIMIT_REACHED to MarketAdviceTone.WARNING
            !input.isCurrentPeriod -> MarketAdviceKind.OFF_PERIOD to MarketAdviceTone.WARNING
            peakPct >= PROFIT_HIGHLIGHT_PCT && friendPct > ownPct ->
                MarketAdviceKind.HIGH_FRIEND to MarketAdviceTone.SUCCESS
            peakPct >= PROFIT_HIGHLIGHT_PCT ->
                MarketAdviceKind.HIGH_OWN to MarketAdviceTone.SUCCESS
            peakPct >= MID_PROFIT_PCT ->
                MarketAdviceKind.MID to MarketAdviceTone.INFO
            else ->
                MarketAdviceKind.LOW to MarketAdviceTone.WARNING
        }

        return CropMarketPlanResult(
            crop = input.crop,
            unitBasePrice = unitBasePrice,
            ownUnitPrice = ownUnitPrice,
            friendUnitPrice = friendUnitPrice,
            sellOwnCount = sellOwnCount,
            sellFriendCount = sellFriendCount,
            remainingCount = remainingCount,
            totalRevenue = totalRevenue,
            ownOnlyRevenue = ownOnlyRevenue,
            friendExtraGain = friendExtraGain,
            nonCurrentLoss = nonCurrentLoss,
            adviceKind = adviceKind,
            adviceTone = adviceTone,
            ownPricePct = ownPct,
            friendPricePct = friendPct,
            dailyRemainingBeforeSale = dailyRemain,
        )
    }

    private data class AllocationSegment(
        val offerIndex: Int,
        val isFriendChannel: Boolean,
        val maxUnits: Int,
        val unitPrice: Int,
        val fullUnitPrice: Int,
        val isCurrentPeriod: Boolean,
        val seedId: Int,
    )

    /**
     * 多作物联合每日 200 上限利润最大化分配：
     * - 每种作物按高价渠道（上限 50）与次高价渠道（上限 `min(剩余库存, 50)`）拆分出边际单价段；
     * - 所有边际段按实际单价降序贪心填充剩余每日额度（因边际收益单调递减且单位占额均为 1，该分配全局最优）；
     * - 若输入中含相同 `seedId` 重复条目，将保留顺序并独立计算其可用额度（调用方通常按作物去重传入）。
     */
    fun maximizeDailyProfit(
        offers: List<CropMarketStockOffer>,
        dailyUsedSoFar: Int = 0,
    ): CropMarketBatchPlanResult {
        val dailyRemain = (DAILY_TOTAL_LIMIT - dailyUsedSoFar.coerceIn(0, DAILY_TOTAL_LIMIT)).coerceAtLeast(0)
        if (offers.isEmpty()) {
            return CropMarketBatchPlanResult(
                lines = emptyList(),
                totalSoldCount = 0,
                remainingDailyQuota = dailyRemain,
                totalRevenue = 0,
                totalNonCurrentLoss = 0,
            )
        }

        val ownUnitPrices = IntArray(offers.size)
        val friendUnitPrices = IntArray(offers.size)
        val fullOwnPrices = IntArray(offers.size)
        val fullFriendPrices = IntArray(offers.size)
        val sanitizedQty = IntArray(offers.size)
        val segments = ArrayList<AllocationSegment>(offers.size * 2)

        for (index in offers.indices) {
            val offer = offers[index]
            val qty = offer.quantity.coerceAtLeast(0)
            sanitizedQty[index] = qty
            val basePrice = if (offer.useKingUnit) offer.crop.kingPrice else offer.crop.basePrice
            val ownPct = offer.ownPricePct.coerceIn(MIN_PRICE_PCT, MAX_PRICE_PCT)
            val friendPct = offer.friendPricePct.coerceIn(MIN_PRICE_PCT, MAX_PRICE_PCT)
            val periodFactor = if (offer.isCurrentPeriod) 1.0 else NON_CURRENT_PERIOD_DISCOUNT_PCT / 100.0

            val fullOwn = (basePrice * (ownPct / 100.0)).roundToInt()
            val fullFriend = (basePrice * (friendPct / 100.0)).roundToInt()
            val actualOwn = (basePrice * (ownPct / 100.0) * periodFactor).roundToInt()
            val actualFriend = (basePrice * (friendPct / 100.0) * periodFactor).roundToInt()

            fullOwnPrices[index] = fullOwn
            fullFriendPrices[index] = fullFriend
            ownUnitPrices[index] = actualOwn
            friendUnitPrices[index] = actualFriend

            if (qty <= 0) continue

            // 将单作物的库存拆为第一优先渠道（高价，至多 50）与第二渠道（余量至多 50）
            val friendFirst = friendPct > ownPct
            val firstCap = minOf(qty, if (friendFirst) FRIEND_PER_CROP_LIMIT else OWN_PER_CROP_LIMIT)
            val secondCap = minOf((qty - firstCap).coerceAtLeast(0), if (friendFirst) OWN_PER_CROP_LIMIT else FRIEND_PER_CROP_LIMIT)

            if (firstCap > 0) {
                segments.add(
                    AllocationSegment(
                        offerIndex = index,
                        isFriendChannel = friendFirst,
                        maxUnits = firstCap,
                        unitPrice = if (friendFirst) actualFriend else actualOwn,
                        fullUnitPrice = if (friendFirst) fullFriend else fullOwn,
                        isCurrentPeriod = offer.isCurrentPeriod,
                        seedId = offer.crop.seedId,
                    ),
                )
            }
            if (secondCap > 0) {
                segments.add(
                    AllocationSegment(
                        offerIndex = index,
                        isFriendChannel = !friendFirst,
                        maxUnits = secondCap,
                        unitPrice = if (friendFirst) actualOwn else actualFriend,
                        fullUnitPrice = if (friendFirst) fullOwn else fullFriend,
                        isCurrentPeriod = offer.isCurrentPeriod,
                        seedId = offer.crop.seedId,
                    ),
                )
            }
        }

        segments.sortWith(
            compareByDescending<AllocationSegment> { it.unitPrice }
                .thenByDescending { it.isCurrentPeriod }
                .thenBy { it.seedId },
        )

        val sellOwn = IntArray(offers.size)
        val sellFriend = IntArray(offers.size)
        var quotaLeft = dailyRemain

        for (seg in segments) {
            if (quotaLeft <= 0) break
            val take = minOf(seg.maxUnits, quotaLeft)
            if (take <= 0) continue
            if (seg.isFriendChannel) {
                sellFriend[seg.offerIndex] += take
            } else {
                sellOwn[seg.offerIndex] += take
            }
            quotaLeft -= take
        }

        var totalSold = 0
        var totalRevenue = 0
        var totalNonCurrentLoss = 0
        val lines = offers.indices.map { i ->
            val offer = offers[i]
            val ownCnt = sellOwn[i]
            val friendCnt = sellFriend[i]
            val sold = ownCnt + friendCnt
            val rem = (sanitizedQty[i] - sold).coerceAtLeast(0)
            val rev = ownCnt * ownUnitPrices[i] + friendCnt * friendUnitPrices[i]
            val fullRev = ownCnt * fullOwnPrices[i] + friendCnt * fullFriendPrices[i]
            val loss = if (offer.isCurrentPeriod) 0 else (fullRev - rev).coerceAtLeast(0)
            totalSold += sold
            totalRevenue += rev
            totalNonCurrentLoss += loss
            CropMarketBatchLine(
                crop = offer.crop,
                sellOwnCount = ownCnt,
                sellFriendCount = friendCnt,
                remainingCount = rem,
                ownUnitPrice = ownUnitPrices[i],
                friendUnitPrice = friendUnitPrices[i],
                revenue = rev,
                nonCurrentLoss = loss,
                isCurrentPeriod = offer.isCurrentPeriod,
            )
        }

        return CropMarketBatchPlanResult(
            lines = lines,
            totalSoldCount = totalSold,
            remainingDailyQuota = quotaLeft,
            totalRevenue = totalRevenue,
            totalNonCurrentLoss = totalNonCurrentLoss,
        )
    }
}
