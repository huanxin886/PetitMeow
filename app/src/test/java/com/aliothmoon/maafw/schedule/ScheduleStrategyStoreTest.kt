package com.aliothmoon.maafw.schedule

import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class ScheduleStrategyStoreTest {

    @Test
    fun `decodeStrategiesLenient skips corrupted entry and preserves remaining valid rules`() {
        val valid1 = ScheduleStrategy(
            id = "sched-valid-1",
            name = "晨间日常",
            runConfigurationId = "cfg-morning",
        )
        val valid2 = ScheduleStrategy(
            id = "sched-valid-2",
            name = "晚间海钓",
            runConfigurationId = "cfg-night",
        )
        val json = Json { ignoreUnknownKeys = true }
        val encoded1 = json.encodeToString(valid1)
        val encoded2 = json.encodeToString(valid2)
        // 中间夹入一条字段类型损坏的规则（trigger 字段非法对象）
        val mixedRaw = """[$encoded1, {"id":"broken-rule","name":123,"trigger":"not-an-object"}, $encoded2]"""

        val decoded = ScheduleStrategyStore.decodeStrategiesLenient(mixedRaw, json)

        assertEquals(2, decoded.size)
        assertEquals(listOf("sched-valid-1", "sched-valid-2"), decoded.map { it.id })
    }

    @Test
    fun `decodeStrategiesLenient returns empty list on non-array or blank input`() {
        assertTrue(ScheduleStrategyStore.decodeStrategiesLenient(null).isEmpty())
        assertTrue(ScheduleStrategyStore.decodeStrategiesLenient("   ").isEmpty())
        assertTrue(ScheduleStrategyStore.decodeStrategiesLenient("""{"not":"array"}""").isEmpty())
        assertTrue(ScheduleStrategyStore.decodeStrategiesLenient("not-json").isEmpty())
    }
}
