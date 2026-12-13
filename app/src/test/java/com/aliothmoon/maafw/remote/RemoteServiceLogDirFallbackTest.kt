package com.aliothmoon.maafw.remote

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

/**
 * 验证 `RemoteServiceImpl.setup()` 日志目录解析与回退策略：
 * - 外部 `logDir` 可写时零改动原样透传；
 * - 外部 `logDir` 不可写时自动回退到受控临时目录，继续调用 `applyGlobalOptions`，不再整段跳过；
 * - 主目录与回退目录均不可写时安全降级不崩溃。
 */
class RemoteServiceLogDirFallbackTest {

    @get:Rule
    val temp = TemporaryFolder()

    @Test
    fun writableExternalLogDirIsUsedDirectlyWithoutFallback() {
        val externalDir = temp.newFolder("external_log")
        val fallbackDir = File(temp.root, "maafw-log-fallback")
        val applied = mutableListOf<Pair<String, Boolean>>()

        val resolved = resolveAndApplyLogDir(
            requestedLogDir = externalDir.absolutePath,
            requestedLogDirWritable = true,
            fallbackLogDir = fallbackDir,
            isDebug = true,
            applyGlobalOptions = { dir, debug -> applied += dir to debug },
            logWarn = {},
            logInfo = {},
        )

        assertEquals(externalDir.absolutePath, resolved.effectiveLogDir)
        assertFalse(resolved.usedFallback)
        assertEquals(listOf(externalDir.absolutePath to true), applied)
        assertFalse("主目录可写时不得多余创建回退目录", fallbackDir.exists())
    }

    @Test
    fun unwritableExternalLogDirFallsBackToControlledDirAndStillAppliesGlobalOptions() {
        val fallbackDir = File(temp.root, "maafw-log/pkg")
        val applied = mutableListOf<Pair<String, Boolean>>()
        val infos = mutableListOf<String>()

        val resolved = resolveAndApplyLogDir(
            requestedLogDir = "/storage/emulated/0/Android/data/pkg/files/log",
            requestedLogDirWritable = false,
            fallbackLogDir = fallbackDir,
            isDebug = false,
            applyGlobalOptions = { dir, debug -> applied += dir to debug },
            degradedReason = "LOG_DIR_UNWRITABLE",
            logWarn = {},
            logInfo = { infos += it },
        )

        assertEquals(fallbackDir.absolutePath, resolved.effectiveLogDir)
        assertTrue(resolved.usedFallback)
        assertTrue(fallbackDir.isDirectory)
        assertEquals(listOf(fallbackDir.absolutePath to false), applied)
        assertTrue(infos.any { it.contains("LOG_DIR_UNWRITABLE") })
    }

    @Test
    fun blankRequestedLogDirAlsoFallsBackAndAppliesGlobalOptions() {
        val fallbackDir = File(temp.root, "maafw-log/blank")
        val applied = mutableListOf<Pair<String, Boolean>>()

        val resolved = resolveAndApplyLogDir(
            requestedLogDir = "   ",
            requestedLogDirWritable = true,
            fallbackLogDir = fallbackDir,
            isDebug = true,
            applyGlobalOptions = { dir, debug -> applied += dir to debug },
            logWarn = {},
            logInfo = {},
        )

        assertEquals(fallbackDir.absolutePath, resolved.effectiveLogDir)
        assertTrue(resolved.usedFallback)
        assertEquals(listOf(fallbackDir.absolutePath to true), applied)
    }

    @Test
    fun unwritableFallbackDegradesGracefullyWithoutThrowing() {
        val fallbackDir = File(temp.root, "unwritable_fallback")
        val applied = mutableListOf<Pair<String, Boolean>>()
        val warns = mutableListOf<String>()

        val resolved = resolveAndApplyLogDir(
            requestedLogDir = "/storage/emulated/0/Android/data/pkg/files/log",
            requestedLogDirWritable = false,
            fallbackLogDir = fallbackDir,
            isDebug = false,
            ensureWritable = { false },
            applyGlobalOptions = { dir, debug -> applied += dir to debug },
            degradedReason = "BOTH_LOG_DIRS_UNWRITABLE",
            logWarn = { warns += it },
            logInfo = {},
        )

        assertNull(resolved.effectiveLogDir)
        assertFalse(resolved.usedFallback)
        assertTrue(applied.isEmpty())
        assertTrue(warns.isNotEmpty())
    }
}
