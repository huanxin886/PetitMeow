package io.github.huanxin886.petitmeow.core.json

import kotlinx.serialization.Serializable
import kotlinx.serialization.SerializationException
import kotlinx.serialization.encodeToString
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

class AppJsonTest {

    @Serializable
    private enum class SampleMode {
        FAST,
        SAFE,
    }

    @Serializable
    private data class SamplePayload(
        val id: String = "default-id",
        val count: Int = 7,
        val mode: SampleMode = SampleMode.SAFE,
    )

    @Test
    fun lenient_ignoresUnknownKeys_allowsLenientSyntax_coercesEnum_andOmitsDefaults() {
        val raw = """{ id: "abc", extraField: 999, mode: "FUTURE_MODE" }"""
        val decoded = AppJson.Lenient.decodeFromString<SamplePayload>(raw)
        assertEquals(SamplePayload(id = "abc", count = 7, mode = SampleMode.SAFE), decoded)

        val encoded = AppJson.Lenient.encodeToString(SamplePayload())
        assertEquals("{}", encoded)
        assertFalse(encoded.contains("\n"))
    }

    @Test
    fun defaultEncoded_encodesDefaults_compactly_andDecodesLeniently() {
        val encoded = AppJson.DefaultEncoded.encodeToString(SamplePayload())
        assertTrue(encoded.contains(""""id":"default-id""""))
        assertTrue(encoded.contains(""""count":7"""))
        assertTrue(encoded.contains(""""mode":"SAFE""""))
        assertFalse(encoded.contains("\n"))

        val decoded = AppJson.DefaultEncoded.decodeFromString<SamplePayload>(
            """{"id":"x","unknown":true,"mode":"UNKNOWN_ENUM"}""",
        )
        assertEquals(SamplePayload(id = "x", count = 7, mode = SampleMode.SAFE), decoded)
    }

    @Test
    fun pretty_formatsWithNewlinesAndDefaults_andDecodesLeniently() {
        val encoded = AppJson.Pretty.encodeToString(SamplePayload())
        assertTrue("Pretty output should contain newlines", encoded.contains("\n"))
        assertTrue("Pretty output should include defaults", encoded.contains(""""id": "default-id""""))
        assertTrue("Pretty output should include count default", encoded.contains(""""count": 7"""))

        val decoded = AppJson.Pretty.decodeFromString<SamplePayload>(
            """{"id":"p","ignored":123,"mode":"LEGACY"}""",
        )
        assertEquals(SamplePayload(id = "p", count = 7, mode = SampleMode.SAFE), decoded)
    }

    @Test
    fun strict_rejectsUnknownKeys_nonStrictSyntax_andUnknownEnums() {
        val valid = AppJson.Strict.decodeFromString<SamplePayload>("""{"id":"ok","count":3,"mode":"FAST"}""")
        assertEquals(SamplePayload(id = "ok", count = 3, mode = SampleMode.FAST), valid)

        // 未知键必须报错
        try {
            AppJson.Strict.decodeFromString<SamplePayload>("""{"id":"ok","unknownKey":1}""")
            fail("AppJson.Strict must reject unknown keys")
        } catch (_: SerializationException) {
            // expected
        }

        // 无引号宽松语法必须报错
        try {
            AppJson.Strict.decodeFromString<SamplePayload>("""{ id: "ok" }""")
            fail("AppJson.Strict must reject unquoted lenient JSON")
        } catch (_: SerializationException) {
            // expected
        }

        // 未知枚举值不允许自动 coerce 回落
        try {
            AppJson.Strict.decodeFromString<SamplePayload>("""{"id":"ok","mode":"FUTURE_ENUM"}""")
            fail("AppJson.Strict must reject unknown enum values")
        } catch (_: SerializationException) {
            // expected
        }

        assertEquals("{}", AppJson.Strict.encodeToString(SamplePayload()))
    }

    @Test
    fun presets_areImmutableSingletonInstancesWithExpectedConfigurations() {
        assertSame(AppJson.Lenient, AppJson.Lenient)
        assertSame(AppJson.DefaultEncoded, AppJson.DefaultEncoded)
        assertSame(AppJson.Pretty, AppJson.Pretty)
        assertSame(AppJson.Strict, AppJson.Strict)

        assertTrue(AppJson.Lenient.configuration.ignoreUnknownKeys)
        assertTrue(AppJson.Lenient.configuration.isLenient)
        assertTrue(AppJson.Lenient.configuration.coerceInputValues)
        assertFalse(AppJson.Lenient.configuration.encodeDefaults)
        assertFalse(AppJson.Lenient.configuration.prettyPrint)

        assertTrue(AppJson.DefaultEncoded.configuration.encodeDefaults)
        assertFalse(AppJson.DefaultEncoded.configuration.prettyPrint)

        assertTrue(AppJson.Pretty.configuration.encodeDefaults)
        assertTrue(AppJson.Pretty.configuration.prettyPrint)

        assertFalse(AppJson.Strict.configuration.ignoreUnknownKeys)
        assertFalse(AppJson.Strict.configuration.isLenient)
        assertFalse(AppJson.Strict.configuration.coerceInputValues)
        assertFalse(AppJson.Strict.configuration.encodeDefaults)
        assertFalse(AppJson.Strict.configuration.prettyPrint)
    }
}
