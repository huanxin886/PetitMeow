package com.aliothmoon.maafw.blueprint

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.Files

class BlueprintRegionExtractorTest {

    private fun appendVarint(out: ByteArrayOutputStream, value: Long) {
        var v = value
        while ((v and 0x7FL.inv()) != 0L) {
            out.write(((v and 0x7FL) or 0x80L).toInt())
            v = v ushr 7
        }
        out.write((v and 0x7FL).toInt())
    }

    private fun appendLenField(out: ByteArrayOutputStream, fieldNum: Int, body: ByteArray) {
        appendVarint(out, (fieldNum.toLong() shl 3) or 2L)
        appendVarint(out, body.size.toLong())
        out.write(body)
    }

    private fun buildSyntheticUblk(
        chunks: List<ChunkInput>,
    ): ByteArray {
        val payload = ByteArrayOutputStream()
        for (c in chunks) {
            val coord = ByteArrayOutputStream()
            appendVarint(coord, (1L shl 3) or 0L)
            appendVarint(coord, c.cx.toLong() and 0xFFFFFFFFL)
            appendVarint(coord, (2L shl 3) or 0L)
            appendVarint(coord, c.cz.toLong() and 0xFFFFFFFFL)

            val chunkBuf = ByteArrayOutputStream()
            appendLenField(chunkBuf, 1, coord.toByteArray())
            appendLenField(chunkBuf, 6, c.elev25)
            appendLenField(chunkBuf, 7, c.water25)
            appendLenField(chunkBuf, 8, c.road16)
            val packedF11 = ByteArrayOutputStream()
            for (sv in c.stamp16) {
                appendVarint(packedF11, sv.toLong() and 0xFFFFFFFFL)
            }
            appendLenField(chunkBuf, 11, packedF11.toByteArray())
            appendLenField(payload, 1, chunkBuf.toByteArray())
        }
        val payloadBytes = payload.toByteArray()
        val header = ByteBuffer.allocate(40).order(ByteOrder.LITTLE_ENDIAN)
        header.put('U'.code.toByte())
        header.put('B'.code.toByte())
        header.put('L'.code.toByte())
        header.put('K'.code.toByte())
        header.putInt(1001)
        header.putInt(2)
        header.putInt(0)
        while (header.position() < 36) header.put(0)
        header.putInt(payloadBytes.size)
        return header.array() + payloadBytes
    }

    private data class ChunkInput(
        val cx: Int,
        val cz: Int,
        val elev25: ByteArray,
        val water25: ByteArray,
        val road16: ByteArray,
        val stamp16: IntArray,
    )

    @Test
    fun `extracts 4-layer elevation water road and oriented stamps 1 to 1 with shift`() {
        // 1 chunk at (90, 65) => gx in [360..363], gz in [260..263]
        // 4x4 layout:
        // - gx=360..362, gz=260..262: raised 3-tier (F6=2) platform
        //   - (360,262)=corner_se, (361,262)=line_h, (362,262)=corner_sw, all on tile-02-farm-soil (F8=13)
        //   - (361,261)=tile-09-green-checker (F8=27)
        // - gx=363, gz=260..263: baseline 2-tier (F6=1) water channel (F7=1)
        val elev25 = ByteArray(25) { 1 } // default 2-tier (F6=1)
        for (dz in 0..3) {
            for (dx in 0..3) {
                elev25[dz * 5 + dx] = 2 // vertices (360..363, 260..263) -> cells (360..362, 260..262) are uniform 3-tier
            }
        }
        val water25 = ByteArray(25) { 0 }
        for (dz in 0..4) {
            water25[dz * 5 + 3] = 1
            water25[dz * 5 + 4] = 1
        }
        val road16 = ByteArray(16) { 0 }
        road16[2 * 4 + 0] = 13 // (360, 262) tile-02-farm-soil
        road16[2 * 4 + 1] = 13 // (361, 262)
        road16[2 * 4 + 2] = 13 // (362, 262)
        road16[1 * 4 + 1] = 27 // (361, 261) tile-09-green-checker

        val stamp16 = IntArray(16) { 0 }
        stamp16[2 * 4 + 0] = 22 or (0 shl 14) // corner_se
        stamp16[2 * 4 + 1] = 19 or (1 shl 14) // line_h
        stamp16[2 * 4 + 2] = 22 or (1 shl 14) // corner_sw

        val tmpDir = Files.createTempDirectory("bp_extract_test").toFile()
        try {
            val ublkFile = File(tmpDir, "test_island.ublk")
            ublkFile.writeBytes(buildSyntheticUblk(listOf(ChunkInput(90, 65, elev25, water25, road16, stamp16))))

            val res = BlueprintRegionExtractor.extractRegion(
                piRoot = null,
                request = BlueprintRegionExtractRequest(
                    sourceMinGx = 360,
                    sourceMaxGx = 363,
                    sourceMinGz = 260,
                    sourceMaxGz = 263,
                    name = "Mini Pond Clone",
                    ublkFile = ublkFile,
                    targetTopLeftGx = 450,
                    targetTopLeftGz = 280,
                    baselineElevation = 2,
                    omitBaselineFlat = true,
                ),
            ).getOrThrow()

            assertEquals("ublk", res.sourceKind)
            assertEquals(4, res.sourceWidth)
            assertEquals(4, res.sourceHeight)
            assertEquals(90, res.shiftDx)
            assertEquals(17, res.shiftDz)
            assertEquals(4, res.roadCellCount)
            assertEquals(3, res.stampCellCount)
            assertEquals(4, res.waterCellCount)
            assertTrue(res.unknownRoadField8Ids.isEmpty())

            // Verify shifted cells map 1:1
            val byCell = HashMap<WorldCell, BlueprintTargetSet>()
            for (t in res.document.targets) {
                for (c in t.footprintCells()) {
                    byCell[c] = t.set
                }
            }
            val nw = byCell[WorldCell(450, 279)]!!
            assertEquals(3, nw.buildLevel)
            assertEquals("tile-02-farm-soil", nw.materialId)
            assertEquals("corner_se", nw.stampId)
            assertNull(nw.waterPresent)

            val topMid = byCell[WorldCell(451, 279)]!!
            assertEquals("line_h", topMid.stampId)
            assertEquals("tile-02-farm-soil", topMid.materialId)

            val ne = byCell[WorldCell(452, 279)]!!
            assertEquals("corner_sw", ne.stampId)

            val inner = byCell[WorldCell(451, 278)]!!
            assertEquals(3, inner.buildLevel)
            assertEquals("tile-09-green-checker", inner.materialId)
            assertNull(inner.stampId)

            val moat = byCell[WorldCell(453, 278)]!!
            assertEquals(true, moat.waterPresent)
            assertEquals(2, moat.buildLevel)
        } finally {
            tmpDir.deleteRecursively()
        }
    }

    @Test
    fun `decodes all five greenfield white line stamp shapes and rotations`() {
        assertEquals("line_v", BlueprintRegionExtractor.decodeWhiteLineStamp(19 or (0 shl 14)))
        assertEquals("line_h", BlueprintRegionExtractor.decodeWhiteLineStamp(19 or (1 shl 14)))
        assertEquals("line_v", BlueprintRegionExtractor.decodeWhiteLineStamp(19 or (2 shl 14)))
        assertEquals("line_h", BlueprintRegionExtractor.decodeWhiteLineStamp(19 or (3 shl 14)))
        assertEquals("tee_e", BlueprintRegionExtractor.decodeWhiteLineStamp(20 or (0 shl 14)))
        assertEquals("tee_s", BlueprintRegionExtractor.decodeWhiteLineStamp(20 or (1 shl 14)))
        assertEquals("tee_w", BlueprintRegionExtractor.decodeWhiteLineStamp(20 or (2 shl 14)))
        assertEquals("tee_n", BlueprintRegionExtractor.decodeWhiteLineStamp(20 or (3 shl 14)))
        assertEquals("cross", BlueprintRegionExtractor.decodeWhiteLineStamp(21))
        assertEquals("corner_se", BlueprintRegionExtractor.decodeWhiteLineStamp(22 or (0 shl 14)))
        assertEquals("corner_sw", BlueprintRegionExtractor.decodeWhiteLineStamp(22 or (1 shl 14)))
        assertEquals("corner_nw", BlueprintRegionExtractor.decodeWhiteLineStamp(22 or (2 shl 14)))
        assertEquals("corner_ne", BlueprintRegionExtractor.decodeWhiteLineStamp(22 or (3 shl 14)))
        assertEquals("arc_se", BlueprintRegionExtractor.decodeWhiteLineStamp(23 or (0 shl 14)))
        assertEquals("arc_sw", BlueprintRegionExtractor.decodeWhiteLineStamp(23 or (1 shl 14)))
        assertEquals("arc_nw", BlueprintRegionExtractor.decodeWhiteLineStamp(23 or (2 shl 14)))
        assertEquals("arc_ne", BlueprintRegionExtractor.decodeWhiteLineStamp(23 or (3 shl 14)))
        assertNull(BlueprintRegionExtractor.decodeWhiteLineStamp(0))
        assertNull(BlueprintRegionExtractor.decodeWhiteLineStamp(99))
    }
}
