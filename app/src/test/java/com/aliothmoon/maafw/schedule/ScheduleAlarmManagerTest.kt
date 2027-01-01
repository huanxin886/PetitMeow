package com.aliothmoon.maafw.schedule

import android.app.AlarmManager
import android.app.PendingIntent
import android.content.Context
import android.content.SharedPreferences
import android.os.SystemClock
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkStatic
import io.mockk.unmockkAll
import io.mockk.verify
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.runTest
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotSame
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/** 漏触发账本：正常链挂上的触发点、闹钟到达的触发点，换新触发点时据此判漏 */
@OptIn(ExperimentalCoroutinesApi::class)
class ScheduleAlarmManagerTest {

    private val platformAlarms = mockk<AlarmManager>(relaxed = true)
    private val ledger = FakePrefs()
    private val prefsByName = mutableMapOf("schedule_alarm_ledger" to ledger)
    private val jobSyncStates = mutableListOf<Boolean>()
    private val context = mockk<Context> {
        every { getSystemService(Context.ALARM_SERVICE) } returns platformAlarms
        every { getSharedPreferences(any(), any()) } answers {
            prefsByName.getOrPut(firstArg()) { FakePrefs() }
        }
    }
    private lateinit var alarms: ScheduleAlarmManager

    /** 同一 requestCode 在作废之前一直是同一个对象，与系统行为一致 */
    private val pendingIntents = mutableMapOf<Int, PendingIntent>()

    private fun newPendingIntent(code: Int): PendingIntent = mockk<PendingIntent>(relaxed = true) {
        every { cancel() } answers { pendingIntents.remove(code) }
    }.also { pendingIntents[code] = it }

    private fun armSlot(id: String): PendingIntent = newPendingIntent(id.hashCode() and 0x7FFFFFFF)

    private val hourly = ScheduleStrategy(
        id = "hourly",
        name = "Hourly",
        scheduleType = ScheduleType.INTERVAL,
        startTimeMs = System.currentTimeMillis() - 7_200_000L,
        intervalHours = 1,
    )

    @Before
    fun setUp() {
        mockkStatic(PendingIntent::class)
        pendingIntents.clear()
        every { PendingIntent.getBroadcast(any(), any(), any(), any()) } answers {
            val code = secondArg<Int>()
            val noCreate = (arg<Int>(3) and PendingIntent.FLAG_NO_CREATE) != 0
            pendingIntents[code] ?: if (noCreate) null else newPendingIntent(code)
        }
        mockkStatic(SystemClock::class)
        every { SystemClock.elapsedRealtime() } returns 30L * 86_400_000L
        jobSyncStates.clear()
        alarms = ScheduleAlarmManager(context) { jobSyncStates += it }
    }

    @After
    fun tearDown() = unmockkAll()

    @Test
    fun missedOnlyAfterGraceAndWhenNotFired() {
        val armed = 1_000_000_000L
        val late = armed + ScheduleAlarmManager.MISSED_GRACE_MS
        assertFalse(ScheduleAlarmManager.isMissed(0L, 0L, late + 1))
        assertFalse(ScheduleAlarmManager.isMissed(armed, 0L, late))
        assertTrue(ScheduleAlarmManager.isMissed(armed, 0L, late + 1))
        assertTrue(ScheduleAlarmManager.isMissed(armed, armed - 1, late + 1))
        assertFalse(ScheduleAlarmManager.isMissed(armed, armed, late + 1))
    }

    @Test
    fun rearmingOverAnUnfiredSlotQueuesItAsMissed() {
        val stale = System.currentTimeMillis() - 3_600_000L
        ledger.data["armed:${hourly.id}"] = stale

        alarms.scheduleNext(hourly)
        assertEquals(
            listOf(ScheduleAlarmManager.MissedTrigger(hourly.id, stale, rebooted = false)),
            alarms.drainMissed(),
        )
        assertTrue(alarms.drainMissed().isEmpty())

        // 之后别的触发点到了：照报
        ledger.data["armed:${hourly.id}"] = stale
        alarms.scheduleNext(hourly)
        alarms.markFired(hourly.id, stale + 3_600_000L)
        assertEquals(1, alarms.drainMissed().size)

        // 同一触发点晚到：不报
        alarms.markFired(hourly.id, stale - 1)
        ledger.data["armed:${hourly.id}"] = stale
        alarms.scheduleNext(hourly)
        alarms.markFired(hourly.id, stale)
        assertTrue(alarms.drainMissed().isEmpty())
    }

    @Test
    fun bootAfterTheTriggerMarksItRebooted() {
        val stale = System.currentTimeMillis() - 3_600_000L
        // 半小时前开机，触发点在那之前
        every { SystemClock.elapsedRealtime() } returns 1_800_000L
        ledger.data["armed:${hourly.id}"] = stale

        alarms.scheduleNext(hourly)

        assertEquals(listOf(ScheduleAlarmManager.MissedTrigger(hourly.id, stale, rebooted = true)), alarms.drainMissed())
    }

    /** 整批重排先撤槽位再排下一环，旧触发点要留到判完漏触发 */
    @Test
    fun rescheduleAllJudgesTheOldSlotBeforeReplacingIt() {
        val stale = System.currentTimeMillis() - 3_600_000L
        ledger.data["armed:${hourly.id}"] = stale

        alarms.rescheduleAll(listOf(hourly))

        assertEquals(1, alarms.drainMissed().size)
        assertTrue((ledger.data["armed:${hourly.id}"] as Long) > System.currentTimeMillis())
    }

    @Test
    fun disablingOrFailingToRescheduleClearsArmedSlot() {
        ledger.data["armed:${hourly.id}"] = 1L
        alarms.cancel(hourly.id)
        assertFalse(ledger.data.containsKey("armed:${hourly.id}"))

        ledger.data["armed:${hourly.id}"] = System.currentTimeMillis() + 3_600_000L
        every { platformAlarms.setExactAndAllowWhileIdle(any(), any(), any()) } throws SecurityException("revoked")
        alarms.scheduleNext(hourly)
        assertFalse(ledger.data.containsKey("armed:${hourly.id}"))
        assertTrue(alarms.drainMissed().isEmpty())
    }

    /** 编辑保存：挂着的重试补的是错过的那一次，留着；没有才撤了重排，旧触发点一起撤 */
    @Test
    fun editKeepsAPendingRetryOtherwiseRearms() {
        val now = System.currentTimeMillis()
        ledger.data["retry:${hourly.id}"] = PendingRetry(now - 60_000L, retryCount = 1, triggerMs = now + 60_000L).encode()
        ledger.data["armed:${hourly.id}"] = now - 60_000L

        alarms.replace(hourly)
        assertTrue(ledger.data.containsKey("retry:${hourly.id}"))
        assertEquals(now - 60_000L, ledger.data["armed:${hourly.id}"])

        ledger.data.remove("retry:${hourly.id}")
        alarms.replace(hourly)
        assertTrue((ledger.data["armed:${hourly.id}"] as Long) > now)
        assertTrue(alarms.drainMissed().isEmpty())
    }

    @Test
    fun forgetDropsTheWholeLedgerOfAStrategy() {
        ledger.data["armed:${hourly.id}"] = 1L
        ledger.data["fired:${hourly.id}"] = 1L
        ledger.data["delivered:${hourly.id}"] = 1L

        alarms.forget(hourly.id)

        assertTrue(ledger.data.keys.none { it.endsWith(hourly.id) })
    }

    @Test
    fun rearmingRevokesTheIntentAHeldAlarmStillPointsAt() {
        assertTrue(alarms.scheduleNext(hourly))
        val held = pendingIntents.values.single()

        assertTrue(alarms.scheduleNext(hourly, afterEpochMs = ledger.data["armed:${hourly.id}"] as Long))

        verify(exactly = 1) { platformAlarms.cancel(held) }
        verify(exactly = 1) { held.cancel() }
        val next = pendingIntents.values.single()
        assertNotSame(held, next)
        verify(exactly = 1) { platformAlarms.setExactAndAllowWhileIdle(any(), any(), next) }
    }

    @Test
    fun processStartHoldLateLeavesOverdueAlarmToPatrol() = runTest {
        val due = System.currentTimeMillis() - 3_600_000L
        val other = hourly.copy(id = "other")
        ledger.data["armed:${hourly.id}"] = due
        val lateSlot = armSlot(hourly.id)
        val otherSlot = armSlot(other.id)

        alarms.rescheduleAll(listOf(hourly, other), holdLate = true)

        assertEquals(due, ledger.data["armed:${hourly.id}"])
        assertTrue(alarms.drainMissed().isEmpty())
        assertTrue((ledger.data["armed:${other.id}"] as Long) > System.currentTimeMillis())
        verify(exactly = 0) { platformAlarms.cancel(lateSlot) }
        verify(exactly = 1) { platformAlarms.cancel(otherSlot) }

        val repaired = alarms.patrol { listOf(hourly, other) }
        assertEquals(1, repaired)
        assertEquals(listOf(due), alarms.drainMissed().map { it.scheduledTimeMs })
    }

    @Test
    fun undoFiredRestoresPreviousFiredAndReparksReplacedSlot() {
        val due = System.currentTimeMillis() - 3_600_000L
        val prev = due - 3_600_000L
        ledger.data["fired:${hourly.id}"] = prev
        ledger.data["armed:${hourly.id}"] = due

        val before = ScheduleAlarmManager.firedAt(context, hourly.id)
        assertTrue(ScheduleTriggerClaim.claim(context, hourly.id, due))
        assertEquals(due, ledger.data["fired:${hourly.id}"])

        ScheduleAlarmManager.undoFired(context, hourly.id, due, before)
        assertEquals(prev, ledger.data["fired:${hourly.id}"])
        alarms.reconcile(listOf(hourly))
        assertEquals(listOf(due), alarms.drainMissed().map { it.scheduledTimeMs })
    }

    @Test
    fun resumeChainRestoresNextAlarmAfterDuplicateDelivery() {
        val delivered = System.currentTimeMillis() - 120_000L
        ledger.data["armed:${hourly.id}"] = delivered

        alarms.resumeChain(hourly, delivered)

        assertTrue((ledger.data["armed:${hourly.id}"] as Long) > delivered)
        assertEquals(listOf(true), jobSyncStates)
    }

    /** 6b943237：同一策略连续被换下的多个宽限内触发点都要保留在集合里，且兼容迁移旧版单 Long */
    @Test
    fun concurrentParkedSlotsStayDistinctAndMigrateLegacyLong() {
        val now = System.currentTimeMillis()
        val legacySlot = now - 4 * 60_000L
        val secondSlot = now - 2 * 60_000L
        ledger.data["parked:${hourly.id}"] = legacySlot
        ledger.data["armed:${hourly.id}"] = secondSlot

        assertTrue(alarms.scheduleNext(hourly))
        val parkedSet = ledger.getStringSet("parked:${hourly.id}", null)
        assertEquals(setOf(legacySlot.toString(), secondSlot.toString()), parkedSet)

        // 仅其中一个到达，另一个仍留在 parked: 集合中等待结算
        alarms.markFired(hourly.id, legacySlot)
        assertEquals(setOf(secondSlot.toString()), ledger.getStringSet("parked:${hourly.id}", null))
    }

    private class FakePrefs : SharedPreferences {
        val data = mutableMapOf<String, Any?>()
        override fun getAll(): MutableMap<String, *> = data.toMutableMap()
        override fun getString(key: String, defValue: String?) = data[key] as? String ?: defValue
        override fun getStringSet(key: String, defValues: MutableSet<String>?): MutableSet<String>? {
            val raw = data[key] ?: return defValues
            @Suppress("UNCHECKED_CAST")
            return (raw as? Set<String>)?.toMutableSet() ?: throw ClassCastException("Not a StringSet: $key")
        }
        override fun getInt(key: String, defValue: Int) = data[key] as? Int ?: defValue
        override fun getLong(key: String, defValue: Long): Long {
            val raw = data[key] ?: return defValue
            return raw as? Long ?: throw ClassCastException("Not a Long: $key")
        }
        override fun getFloat(key: String, defValue: Float) = data[key] as? Float ?: defValue
        override fun getBoolean(key: String, defValue: Boolean) = data[key] as? Boolean ?: defValue
        override fun contains(key: String) = key in data
        override fun registerOnSharedPreferenceChangeListener(l: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
        override fun unregisterOnSharedPreferenceChangeListener(l: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
        override fun edit(): SharedPreferences.Editor = object : SharedPreferences.Editor {
            private val ops = mutableListOf<(MutableMap<String, Any?>) -> Unit>()
            override fun putString(key: String, value: String?) = apply { ops += { it[key] = value } }
            override fun putStringSet(key: String, values: MutableSet<String>?) = apply {
                val copy = values?.toMutableSet()
                ops += { if (copy == null) it.remove(key) else it[key] = copy }
            }
            override fun putInt(key: String, value: Int) = apply { ops += { it[key] = value } }
            override fun putLong(key: String, value: Long) = apply { ops += { it[key] = value } }
            override fun putFloat(key: String, value: Float) = apply { ops += { it[key] = value } }
            override fun putBoolean(key: String, value: Boolean) = apply { ops += { it[key] = value } }
            override fun remove(key: String) = apply { ops += { it.remove(key) } }
            override fun clear() = apply { ops += { it.clear() } }
            override fun commit(): Boolean {
                ops.forEach { it(data) }
                return true
            }

            override fun apply() {
                commit()
            }
        }
    }
}
