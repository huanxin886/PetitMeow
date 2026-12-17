package com.aliothmoon.maafw.stats

import java.io.File
import java.nio.file.Files
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class CastCalibrationRepositoryTest {

    @Test
    fun readSummaryAndResetByStrategyAndAllWorkAtomically() {
        val dir = Files.createTempDirectory("cast-calib-repo-test").toFile()
        try {
            val file = File(dir, CastCalibrationRepository.FILE_NAME)
            file.writeText(
                """
                {
                  "schema_version": 1,
                  "entries": {
                    "v034_classic:1280x720": {"kx": 1.72, "ky": 1.65},
                    "v034_classic:1920x1080:s1080:d280": {"kx": 1.80, "ky": 1.71},
                    "flick_cast:1280x720": {"kx": 2.15, "ky": 1.98}
                  }
                }
                """.trimIndent(),
                Charsets.UTF_8,
            )

            val initial = CastCalibrationRepository.readSummary(file)
            assertTrue(initial.fileExists)
            assertEquals(3, initial.totalCount)
            assertEquals(2, initial.strategyCounts["v034_classic"])
            assertEquals(1, initial.strategyCounts["flick_cast"])

            val removedStrategy = CastCalibrationRepository.resetByStrategy("v034_classic", file)
            assertEquals(2, removedStrategy)
            val afterPartial = CastCalibrationRepository.readSummary(file)
            assertEquals(1, afterPartial.totalCount)
            assertEquals("flick_cast", afterPartial.entries.single().strategy)
            assertEquals(2.15, afterPartial.entries.single().kx!!, 1e-6)

            val removedAll = CastCalibrationRepository.resetAll(file)
            assertEquals(1, removedAll)
            assertFalse(file.exists())
            assertTrue(CastCalibrationRepository.readSummary(file).isEmpty)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun malformedOrWrongSchemaReturnsEmptyGracefully() {
        val dir = Files.createTempDirectory("cast-calib-corrupt-test").toFile()
        try {
            val file = File(dir, CastCalibrationRepository.FILE_NAME)
            file.writeText("{not valid json", Charsets.UTF_8)
            assertTrue(CastCalibrationRepository.readSummary(file).isEmpty)

            file.writeText("""{"schema_version":99,"entries":{"v034_classic:1280x720":{"kx":1.5}}}""", Charsets.UTF_8)
            assertTrue(CastCalibrationRepository.readSummary(file).isEmpty)
        } finally {
            dir.deleteRecursively()
        }
    }
}
