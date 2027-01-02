package com.aliothmoon.maafw.creature

import java.time.Instant
import java.time.ZoneId
import java.time.ZoneOffset
import java.util.Locale

/** 游戏内生物出没季节（遵循本地日历月份划分，独立于区服日夜时钟）。 */
enum class CreatureSeason(val wire: String) {
    SPRING("spring"),
    SUMMER("summer"),
    AUTUMN("autumn"),
    WINTER("winter"),
    ;

    companion object {
        fun fromWire(raw: String?): CreatureSeason? = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "spring" -> SPRING
            "summer" -> SUMMER
            "autumn", "fall" -> AUTUMN
            "winter" -> WINTER
            else -> null
        }
    }
}

/** 游戏内生物出没时段。 */
enum class CreatureTimeOfDay(val wire: String) {
    DAY("day"),
    NIGHT("night"),
    ;

    companion object {
        fun fromWire(raw: String?): CreatureTimeOfDay? = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "day" -> DAY
            "night" -> NIGHT
            else -> null
        }
    }
}

/** 游戏内生物出没天气。 */
enum class CreatureWeather(val wire: String) {
    CLEAR("clear"),
    RAIN("rain"),
    SNOW("snow"),
    ;

    companion object {
        fun fromWire(raw: String?): CreatureWeather? = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "clear", "sunny" -> CLEAR
            "rain", "rainy" -> RAIN
            "snow", "snowy" -> SNOW
            else -> null
        }
    }
}

/** 游戏服务器区服及其固定时区偏移（用于推算服务器日夜时钟）。 */
enum class GameServerRegion(val wire: String, val utcOffsetHours: Int) {
    CN("cn", 8),
    ASIA("asia", 8),
    EUROPE("europe", 1),
    AMERICA("america", -5),
    ;

    fun zoneOffset(): ZoneOffset = ZoneOffset.ofHours(utcOffsetHours)

    companion object {
        fun fromWire(raw: String?): GameServerRegion = when (raw?.trim()?.lowercase(Locale.ROOT)) {
            "asia", "tw_hk_mo" -> ASIA
            "europe", "eu" -> EUROPE
            "america", "na" -> AMERICA
            else -> CN
        }
    }
}

/**
 * 服务器日照区间配置（分钟制 `0..1439`）。
 * 对齐桌面端 `creatureTimeOfDay.ts`：合法白昼长度需落在 6h..18h 之间，越界自动回退默认 `07:00..16:00`。
 */
data class SunHoursConfig(
    val sunriseMinutes: Int = DEFAULT_SUNRISE_MINUTES,
    val sunsetMinutes: Int = DEFAULT_SUNSET_MINUTES,
) {
    val isValid: Boolean
        get() {
            val daylight = sunsetMinutes - sunriseMinutes
            return sunriseMinutes in 0..<MINUTES_PER_DAY &&
                sunsetMinutes in 1..MINUTES_PER_DAY &&
                daylight in MIN_DAYLIGHT_MINUTES..MAX_DAYLIGHT_MINUTES
        }

    fun normalized(): SunHoursConfig = if (isValid) this else DEFAULT

    companion object {
        const val MINUTES_PER_DAY: Int = 24 * 60
        const val DEFAULT_SUNRISE_MINUTES: Int = 7 * 60
        const val DEFAULT_SUNSET_MINUTES: Int = 16 * 60
        const val MIN_DAYLIGHT_MINUTES: Int = 6 * 60
        const val MAX_DAYLIGHT_MINUTES: Int = 18 * 60

        val DEFAULT: SunHoursConfig = SunHoursConfig(
            sunriseMinutes = DEFAULT_SUNRISE_MINUTES,
            sunsetMinutes = DEFAULT_SUNSET_MINUTES,
        )

        private val CLOCK_TIME_REGEX = Regex("^([01]?\\d|2[0-3])(?::([0-5]\\d))?$")

        fun parseMinutes(raw: String?): Int? {
            val match = CLOCK_TIME_REGEX.matchEntire(raw?.trim().orEmpty()) ?: return null
            val hour = match.groupValues[1].toIntOrNull() ?: return null
            val minute = match.groupValues[2].takeIf { it.isNotEmpty() }?.toIntOrNull() ?: 0
            return hour * 60 + minute
        }

        fun parse(sunrise: String?, sunset: String?): SunHoursConfig {
            val start = parseMinutes(sunrise) ?: return DEFAULT
            val end = parseMinutes(sunset) ?: return DEFAULT
            return SunHoursConfig(start, end).normalized()
        }
    }
}

/** 模拟游戏时钟覆盖项（支持单独或组合模拟季节、具体时刻/时段与天气）。 */
data class GameClockOverride(
    val simulatedSeason: CreatureSeason? = null,
    val simulatedTimeOfDay: CreatureTimeOfDay? = null,
    val simulatedMinuteOfDay: Int? = null,
    val simulatedWeather: CreatureWeather? = null,
) {
    val isSimulating: Boolean
        get() = simulatedSeason != null ||
            simulatedTimeOfDay != null ||
            simulatedMinuteOfDay != null ||
            simulatedWeather != null

    companion object {
        val NONE: GameClockOverride = GameClockOverride()
    }
}

/** 某一时刻的游戏内实时/模拟时钟快照。 */
data class GameClockSnapshot(
    val epochMs: Long,
    val server: GameServerRegion,
    val serverHour: Int,
    val serverMinute: Int,
    val liveSeason: CreatureSeason,
    val liveTimeOfDay: CreatureTimeOfDay,
    val effectiveSeason: CreatureSeason,
    val effectiveTimeOfDay: CreatureTimeOfDay,
    val effectiveWeather: CreatureWeather?,
    val isSimulating: Boolean,
    val minutesUntilNextPhase: Int,
    val nextTimeOfDay: CreatureTimeOfDay,
    val sunHours: SunHoursConfig,
) {
    val weatherImpossibleInSeason: Boolean
        get() = effectiveWeather != null &&
            GameClockEngine.isWeatherImpossibleInSeason(effectiveSeason, effectiveWeather)
}

/**
 * 游戏内实时钟引擎：
 * - 按本地日历推算当季（春 3–5、夏 6–8、秋 9–11、冬 12/1/2）；
 * - 按所选区服固定时区与日照区间推算当前游戏时段（白天/夜晚）与距下个时段的剩余分钟数；
 * - 支持模拟季节、时段/具体时刻与天气，用于「当前可抓」筛选与提前规划。
 */
object GameClockEngine {
    /** 生物图鉴季节跟随本地日历，与服务器日夜时区解耦。 */
    fun seasonAt(
        epochMs: Long,
        localZoneId: ZoneId = ZoneId.systemDefault(),
    ): CreatureSeason {
        val month = Instant.ofEpochMilli(epochMs).atZone(localZoneId).monthValue
        return when (month) {
            in 3..5 -> CreatureSeason.SPRING
            in 6..8 -> CreatureSeason.SUMMER
            in 9..11 -> CreatureSeason.AUTUMN
            else -> CreatureSeason.WINTER
        }
    }

    /** 按服务器时区与有效日照区间推算当前白天或夜晚。 */
    fun timeOfDayAt(
        epochMs: Long,
        server: GameServerRegion = GameServerRegion.CN,
        sunHours: SunHoursConfig = SunHoursConfig.DEFAULT,
    ): CreatureTimeOfDay {
        val normalizedSun = sunHours.normalized()
        val serverDateTime = Instant.ofEpochMilli(epochMs).atOffset(server.zoneOffset())
        val minuteOfDay = serverDateTime.hour * 60 + serverDateTime.minute
        return timeOfDayForMinute(minuteOfDay, normalizedSun)
    }

    fun timeOfDayForMinute(
        minuteOfDay: Int,
        sunHours: SunHoursConfig = SunHoursConfig.DEFAULT,
    ): CreatureTimeOfDay {
        val normalizedSun = sunHours.normalized()
        val wrapped = ((minuteOfDay % SunHoursConfig.MINUTES_PER_DAY) + SunHoursConfig.MINUTES_PER_DAY) %
            SunHoursConfig.MINUTES_PER_DAY
        return if (wrapped in normalizedSun.sunriseMinutes..<normalizedSun.sunsetMinutes) {
            CreatureTimeOfDay.DAY
        } else {
            CreatureTimeOfDay.NIGHT
        }
    }

    fun parseSunHours(sunrise: String?, sunset: String?): SunHoursConfig =
        SunHoursConfig.parse(sunrise, sunset)

    /** 冬季不会出现雨天（常年雨天限定生物在冬季不可遇）。 */
    fun isWeatherImpossibleInSeason(
        season: CreatureSeason,
        weather: CreatureWeather,
    ): Boolean = season == CreatureSeason.WINTER && weather == CreatureWeather.RAIN

    /** 计算对齐到下一个整分钟边界所需的延迟毫秒数（保证跨日夜与跨零点准时刷新）。 */
    fun delayUntilNextMinuteMs(nowMs: Long): Long {
        val rem = nowMs % 60_000L
        val positiveRem = if (rem < 0L) rem + 60_000L else rem
        return 60_000L - positiveRem
    }

    /** 构建实时或带模拟覆写的完整游戏时钟快照。 */
    fun snapshot(
        nowMs: Long = System.currentTimeMillis(),
        server: GameServerRegion = GameServerRegion.CN,
        sunHours: SunHoursConfig = SunHoursConfig.DEFAULT,
        override: GameClockOverride = GameClockOverride.NONE,
        localZoneId: ZoneId = ZoneId.systemDefault(),
    ): GameClockSnapshot {
        val normalizedSun = sunHours.normalized()
        val serverDateTime = Instant.ofEpochMilli(nowMs).atOffset(server.zoneOffset())
        val liveMinuteOfDay = serverDateTime.hour * 60 + serverDateTime.minute
        val liveSeason = seasonAt(nowMs, localZoneId)
        val liveTime = timeOfDayForMinute(liveMinuteOfDay, normalizedSun)

        val effectiveMinuteOfDay = override.simulatedMinuteOfDay?.let {
            ((it % SunHoursConfig.MINUTES_PER_DAY) + SunHoursConfig.MINUTES_PER_DAY) %
                SunHoursConfig.MINUTES_PER_DAY
        } ?: liveMinuteOfDay

        val effectiveSeason = override.simulatedSeason ?: liveSeason
        val effectiveTime = override.simulatedTimeOfDay
            ?: override.simulatedMinuteOfDay?.let { timeOfDayForMinute(it, normalizedSun) }
            ?: liveTime

        val (minutesUntilNext, nextPhase) = computeNextPhase(
            minuteOfDay = effectiveMinuteOfDay,
            effectiveTime = effectiveTime,
            forcedTimeOverride = override.simulatedTimeOfDay != null,
            sunHours = normalizedSun,
        )

        return GameClockSnapshot(
            epochMs = nowMs,
            server = server,
            serverHour = effectiveMinuteOfDay / 60,
            serverMinute = effectiveMinuteOfDay % 60,
            liveSeason = liveSeason,
            liveTimeOfDay = liveTime,
            effectiveSeason = effectiveSeason,
            effectiveTimeOfDay = effectiveTime,
            effectiveWeather = override.simulatedWeather,
            isSimulating = override.isSimulating,
            minutesUntilNextPhase = minutesUntilNext,
            nextTimeOfDay = nextPhase,
            sunHours = normalizedSun,
        )
    }

    private fun computeNextPhase(
        minuteOfDay: Int,
        effectiveTime: CreatureTimeOfDay,
        forcedTimeOverride: Boolean,
        sunHours: SunHoursConfig,
    ): Pair<Int, CreatureTimeOfDay> {
        if (forcedTimeOverride) {
            val next = if (effectiveTime == CreatureTimeOfDay.DAY) {
                CreatureTimeOfDay.NIGHT
            } else {
                CreatureTimeOfDay.DAY
            }
            return 0 to next
        }
        return if (effectiveTime == CreatureTimeOfDay.DAY) {
            val remaining = (sunHours.sunsetMinutes - minuteOfDay).coerceAtLeast(1)
            remaining to CreatureTimeOfDay.NIGHT
        } else {
            val remaining = if (minuteOfDay < sunHours.sunriseMinutes) {
                sunHours.sunriseMinutes - minuteOfDay
            } else {
                SunHoursConfig.MINUTES_PER_DAY - minuteOfDay + sunHours.sunriseMinutes
            }
            remaining.coerceAtLeast(1) to CreatureTimeOfDay.DAY
        }
    }
}
