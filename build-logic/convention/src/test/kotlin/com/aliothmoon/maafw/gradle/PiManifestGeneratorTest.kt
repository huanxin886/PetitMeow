package com.aliothmoon.maafw.gradle

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.long
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class PiManifestGeneratorTest {

    @get:Rule
    val temp = TemporaryFolder()

    private fun createZip(name: String, entries: List<Pair<String, String>>): File {
        val file = temp.newFile(name)
        ZipOutputStream(file.outputStream()).use { zos ->
            for ((path, content) in entries) {
                zos.putNextEntry(ZipEntry(path))
                zos.write(content.toByteArray(Charsets.UTF_8))
                zos.closeEntry()
            }
        }
        return file
    }

    @Test
    fun `manifest is deterministic across zip entry ordering and omits timestamps`() {
        val zipA = createZip(
            "a.zip",
            listOf(
                "resource/z.json" to """{"z":1}""",
                "interface.json" to """{"interface_version":2}""",
                "resource/a.json" to """{"a":2}""",
            ),
        )
        val zipB = createZip(
            "b.zip",
            listOf(
                "resource/a.json" to """{"a":2}""",
                "resource/z.json" to """{"z":1}""",
                "interface.json" to """{"interface_version":2}""",
            ),
        )

        val outA = File(temp.root, "manifest-a.json")
        val outB = File(temp.root, "manifest-b.json")
        val mA = writePiManifestForZip(zipA, outA)
        val mB = writePiManifestForZip(zipB, outB)

        val jsonA = outA.readText(Charsets.UTF_8)
        val jsonB = outB.readText(Charsets.UTF_8)
        assertEquals(jsonA, jsonB)
        assertEquals(mA.manifestSha256, mB.manifestSha256)
        assertEquals(
            listOf("interface.json", "resource/a.json", "resource/z.json"),
            mA.entries.map { it.path },
        )
        assertFalse("manifest must not include timestamps", "timestamp" in jsonA.lowercase())
        assertFalse("manifest must not include generatedAt", "generated" in jsonA.lowercase())

        val parsed = Json.parseToJsonElement(jsonA).jsonObject
        assertEquals(1, parsed["schemaVersion"]!!.jsonPrimitive.int)
        assertEquals(64, parsed["manifestSha256"]!!.jsonPrimitive.content.length)
        val arr = parsed["entries"]!!.jsonArray
        assertEquals(3, arr.size)
        assertEquals("interface.json", arr[0].jsonObject["path"]!!.jsonPrimitive.content)
        assertEquals("""{"interface_version":2}""".length.toLong(), arr[0].jsonObject["size"]!!.jsonPrimitive.long)
        assertEquals(64, arr[0].jsonObject["sha256"]!!.jsonPrimitive.content.length)
    }

    @Test
    fun `manifest excludes protected overrides entries and changes sha when content changes`() {
        val zip1 = createZip(
            "v1.zip",
            listOf(
                "interface.json" to """{"v":1}""",
                "overrides/profiles/1280x720.json" to """{"user":true}""",
            ),
        )
        val zip2 = createZip(
            "v2.zip",
            listOf(
                "interface.json" to """{"v":2}""",
            ),
        )

        val m1 = buildPiManifestFromZip(zip1)
        val m2 = buildPiManifestFromZip(zip2)

        assertEquals(listOf("interface.json"), m1.entries.map { it.path })
        assertTrue(m1.manifestSha256 != m2.manifestSha256)
    }
}
