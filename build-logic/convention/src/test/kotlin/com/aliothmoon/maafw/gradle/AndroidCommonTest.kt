package com.aliothmoon.maafw.gradle

import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Test

class AndroidCommonTest {

    @Test
    fun `default parallel forks stay conservative on CI and cap at 8 on high-core hosts`() {
        assertEquals(2, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 2, overrideRaw = null))
        assertEquals(2, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 4, overrideRaw = null))
        assertEquals(4, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 8, overrideRaw = null))
        assertEquals(8, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 16, overrideRaw = null))
        assertEquals(8, UnitTestParallelism.resolveMaxParallelForks(availableProcessors = 32, overrideRaw = "  "))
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

    @Test
    fun `abi resolver defaults to shipped universal set, honors single ABI and fallback, and rejects unknown ABIs`() {
        assertEquals(SHIPPED_ABIS, resolveTargetAbis(emptyList(), emptyList(), "build.debugAbi"))
        assertEquals(listOf("arm64-v8a"), resolveTargetAbis(listOf("arm64-v8a"), emptyList(), "build.debugAbi"))
        assertEquals(listOf("x86_64"), resolveTargetAbis(emptyList(), listOf("x86_64"), "build.abi"))
        assertEquals(
            listOf("arm64-v8a"),
            resolveTargetAbis(listOf("arm64-v8a", "arm64-v8a"), listOf("x86_64"), "build.releaseAbi"),
        )
        assertEquals("arm64-v8a", packageAbi(listOf("arm64-v8a")))
        assertEquals("universal", packageAbi(SHIPPED_ABIS))
        assertThrows(IllegalArgumentException::class.java) {
            resolveTargetAbis(listOf("armeabi-v7a"), emptyList(), "build.debugAbi")
        }
    }

    @Test
    fun `shipped locale filters retain traditional chinese alongside simplified chinese and english`() {
        assertEquals(listOf("zh", "zh-rCN", "zh-rTW", "en"), SHIPPED_LOCALE_FILTERS)
    }

    @Test
    fun `agent abi pattern resolver filters profile abis to target variant abis`() {
        assertEquals(
            listOf("arm64-v8a"),
            resolveAgentAbiPatterns(listOf("arm64-v8a", "x86_64"), listOf("arm64-v8a")),
        )
        assertEquals(
            listOf("x86_64"),
            resolveAgentAbiPatterns(listOf("arm64-v8a", "x86_64"), listOf("x86_64")),
        )
        assertEquals(
            listOf("arm64-v8a", "x86_64"),
            resolveAgentAbiPatterns(listOf("arm64-v8a", "x86_64"), listOf("arm64-v8a", "x86_64")),
        )
        assertEquals(
            listOf("arm64-v8a"),
            resolveAgentAbiPatterns(listOf("*"), listOf("arm64-v8a", "arm64-v8a")),
        )
        assertEquals(
            emptyList<String>(),
            resolveAgentAbiPatterns(listOf("arm64-v8a"), listOf("x86_64")),
        )
    }
}
