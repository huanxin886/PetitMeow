package com.aliothmoon.maafw.schedule

import android.content.Context
import android.content.SharedPreferences
import androidx.core.content.edit
import timber.log.Timber

/** 定时触发到达本进程的来源，用于多入口/重投去重与诊断 */
enum class ScheduleTriggerSource(val wire: String) {
    ALARM("alarm"),
    ;

    companion object {
        fun fromWire(wire: String?): ScheduleTriggerSource =
            entries.firstOrNull { it.wire == wire } ?: ALARM
    }
}

/**
 * 定时触发认领与跨进程重投去重账本（落在独立 SharedPreferences，不依赖 Koin）
 *
 * - [claim]：在收到闹钟广播时抢先检查本次原定时刻是否已启动过服务；若未启动则立即同步落盘
 *   [ScheduleAlarmManager.markFired]，避免随后冷启动重排误判漏触发。
 * - [markStarted]：服务启动成功后记录该策略最近一次已启动的原定时刻，防止同一触发被重复拉起。
 */
internal object ScheduleTriggerClaim {

    private const val PREFS_NAME = "schedule_started"
    private const val SOURCE_PREFIX = "src:"
    private val lock = Any()

    /**
     * 认领指定原定时刻的触发权
     * @return false 表示本次原定时刻已启动过服务，应丢弃本次重投并仅补接后续闹钟链
     */
    fun claim(context: Context, strategyId: String, scheduledTimeMs: Long): Boolean {
        if (scheduledTimeMs <= 0L) return true
        return synchronized(lock) {
            try {
                if (started(context).getLong(strategyId, 0L) == scheduledTimeMs) return@synchronized false
                ScheduleAlarmManager.markFired(context, strategyId, scheduledTimeMs)
                true
            } catch (e: Exception) {
                Timber.w(e, "Schedule claim failed: %s", strategyId)
                true
            }
        }
    }

    /** 记录本次触发已成功拉起执行服务 */
    fun markStarted(
        context: Context,
        strategyId: String,
        scheduledTimeMs: Long,
        source: ScheduleTriggerSource = ScheduleTriggerSource.ALARM,
    ) {
        if (scheduledTimeMs <= 0L) return
        synchronized(lock) {
            runCatching {
                started(context).edit(commit = true) {
                    putLong(strategyId, scheduledTimeMs)
                    putString(SOURCE_PREFIX + strategyId, source.wire)
                }
            }.onFailure { Timber.w(it, "Schedule markStarted failed: %s", strategyId) }
        }
    }

    /** 查询指定触发时刻是否已启动过服务；命中返回来源，否则返回 null */
    fun startedBy(context: Context, strategyId: String, scheduledTimeMs: Long): ScheduleTriggerSource? {
        if (scheduledTimeMs <= 0L) return null
        return synchronized(lock) {
            val prefs = started(context)
            if (prefs.getLong(strategyId, 0L) != scheduledTimeMs) return@synchronized null
            ScheduleTriggerSource.fromWire(prefs.getString(SOURCE_PREFIX + strategyId, null))
        }
    }

    /** 删除策略时清掉对应去重记录 */
    fun forget(context: Context, strategyId: String) {
        synchronized(lock) {
            runCatching {
                val prefs = started(context)
                if (prefs.contains(strategyId) || prefs.contains(SOURCE_PREFIX + strategyId)) {
                    prefs.edit {
                        remove(strategyId)
                        remove(SOURCE_PREFIX + strategyId)
                    }
                }
            }.onFailure { Timber.w(it, "Schedule claim forget failed: %s", strategyId) }
        }
    }

    private fun started(context: Context): SharedPreferences =
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
}
