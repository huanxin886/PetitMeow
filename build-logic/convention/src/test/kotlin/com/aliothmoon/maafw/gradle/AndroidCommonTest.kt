package com.aliothmoon.maafw.gradle

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Test

class AndroidCommonTest {

    @Test
    fun `default parallel forks stay conservative on CI and cap at 10 on high-core hosts`() {
        assertEquals(2, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 2, overrideRaw = null))
        assertEquals(2, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 4, overrideRaw = null))
        assertEquals(4, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 8, overrideRaw = null))
        assertEquals(8, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 16, overrideRaw = null))
        assertEquals(10, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 32, overrideRaw = "  "))
    }

    @Test
    fun `explicit property override accepts positive integers and rejects invalid values`() {
        assertEquals(1, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 32, overrideRaw = "1"))
        assertEquals(6, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 4, overrideRaw = " 6 "))
        assertThrows(IllegalArgumentException::class.java) {
            UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 16, overrideRaw = "0")
        }
        assertThrows(IllegalArgumentException::class.java) {
            UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 16, overrideRaw = "-2")
        }
        assertThrows(IllegalArgumentException::class.java) {
            UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 16, overrideRaw = "abc")
        }
    }
}
