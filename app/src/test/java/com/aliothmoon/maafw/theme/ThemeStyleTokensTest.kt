package com.aliothmoon.maafw.theme

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.unit.dp
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ThemeStyleTokensTest {

    @Test
    fun `exactly two canonical ThemeStyle entries exist`() {
        assertEquals(listOf(ThemeStyle.DEFAULT, ThemeStyle.ARC), ThemeStyle.entries)
        assertEquals("DEFAULT", ThemeStyle.DEFAULT.name)
        assertEquals("ARC", ThemeStyle.ARC.name)
    }

    @Test
    fun `toPureBlack keeps OLED separation and raised card containers distinct from pure black`() {
        ThemeStyle.entries.forEach { style ->
            val tokens = styleTokensOf(style)
            val normalDark = colorSchemeOf(style, dark = true, pureBlack = false)
            val pureDark = colorSchemeOf(style, dark = true, pureBlack = true)

            assertNotEquals("Normal dark background must differ from pure black for $style", Color.Black, normalDark.background)
            assertEquals(Color.Black, pureDark.background)
            assertEquals(Color.Black, pureDark.surface)
            assertTrue(pureDark.isPureBlackSurface())

            assertNotEquals("surfaceContainer must stay raised for $style", Color.Black, pureDark.surfaceContainer)
            assertNotEquals("surfaceVariant must stay raised for $style", Color.Black, pureDark.surfaceVariant)
            assertNotEquals("surfaceContainerHigh must stay raised for $style", Color.Black, pureDark.surfaceContainerHigh)
            assertNotEquals("outline must stay legible for $style", Color.Black, pureDark.outline)

            assertNotNull("Card border fallback required in PureDark for $style", cardBorderOf(pureDark, tokens))
        }
    }

    @Test
    fun `cardBorderOf respects tonal elevation and glass fallback rules`() {
        ThemeStyle.entries.forEach { style ->
            val tokens = styleTokensOf(style)
            val light = colorSchemeOf(style, dark = false)
            val dark = colorSchemeOf(style, dark = true)
            if (tokens.useTonalElevationOnly) {
                assertNull("Expected borderless light card for $style", cardBorderOf(light, tokens))
                assertNull("Expected borderless dark card for $style", cardBorderOf(dark, tokens))
                assertNotNull("Expected glass fallback border for $style", cardBorderOf(light.toGlass(), tokens))
            } else {
                assertNotNull("Expected bordered light card for $style", cardBorderOf(light, tokens))
                assertNotNull("Expected bordered dark card for $style", cardBorderOf(dark, tokens))
            }
        }
    }

    @Test
    fun `toGlass keeps background transparent and applies surfaceAlpha across all presets`() {
        ThemeStyle.entries.forEach { style ->
            listOf(false, true).forEach { dark ->
                val glass = colorSchemeOf(style, dark = dark).toGlass(0.75f)
                assertEquals(Color.Transparent, glass.background)
                assertEquals(0.75f, glass.surface.alpha, 0.001f)
                assertEquals(0.75f, glass.surfaceContainer.alpha, 0.001f)
                assertEquals(1f, glass.onSurface.alpha, 0.001f)
            }
        }
    }

    @Test
    fun `paletteOf returns valid opaque contrasting semantic tones for every preset`() {
        ThemeStyle.entries.forEach { style ->
            listOf(false, true).forEach { dark ->
                val palette = paletteOf(style, dark)
                val tones = listOf(palette.success, palette.warning, palette.info, palette.violet, palette.neutral)
                tones.forEach { tone ->
                    assertNotEquals(Color.Unspecified, tone.content)
                    assertNotEquals(Color.Unspecified, tone.container)
                    assertEquals(1f, tone.content.alpha, 0.001f)
                    assertEquals(1f, tone.container.alpha, 0.001f)
                    assertNotEquals("content and container must differ for $style dark=$dark", tone.content, tone.container)
                }
                assertNotEquals(Color.Unspecified, palette.switchOff)
                assertEquals(1f, palette.switchOff.alpha, 0.001f)
                assertEquals(4, palette.accents.size)
            }
        }
    }

    @Test
    fun `styleTokensOf exposes valid positive geometry and damped physical motion bounds`() {
        ThemeStyle.entries.forEach { style ->
            val tokens = styleTokensOf(style)
            assertTrue("card radius > 0 for $style", tokens.radii.card > 0.dp)
            assertTrue("button radius > 0 for $style", tokens.radii.button > 0.dp)
            assertTrue("inner radius > 0 for $style", tokens.radii.inner > 0.dp)
            assertTrue("segment radius > 0 for $style", tokens.radii.segment > 0.dp)
            assertTrue("large radius > 0 for $style", tokens.radii.large > 0.dp)
            assertTrue("navPill radius > 0 for $style", tokens.radii.navPill > 0.dp)
            assertTrue("cardPaddingHorizontal > 0 for $style", tokens.cardPaddingHorizontal > 0.dp)
            assertTrue("cardPaddingVertical > 0 for $style", tokens.cardPaddingVertical > 0.dp)
            assertTrue("sectionSpacing > 0 for $style", tokens.sectionSpacing > 0.dp)
            assertTrue("pressScale out of range for $style: ${tokens.pressScale}", tokens.pressScale in 0.94f..1.0f)
            assertTrue("springDamping out of range for $style: ${tokens.springDamping}", tokens.springDamping in 0.7f..1.0f)
            assertTrue("springStiffness > 0 for $style", tokens.springStiffness > 0f)

            val spring = MaaMotion.styleSpring<Float>(tokens)
            assertEquals(tokens.springDamping, spring.dampingRatio, 0.0001f)
            assertEquals(tokens.springStiffness, spring.stiffness, 0.0001f)
        }

        assertEquals(MaaNavBarStyle.CLASSIC_FLAT, styleTokensOf(ThemeStyle.DEFAULT).navBarStyle)
        assertFalse(styleTokensOf(ThemeStyle.DEFAULT).useTonalElevationOnly)
    }

    @Test
    fun `parseThemeStyle falls back unknown and retired values to DEFAULT without throwing`() {
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("DEFAULT"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("  DEFAULT  "))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle(""))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("   "))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("UNKNOWN_STYLE"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("RETIRED_PRESET"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("default"))
    }

    @Test
    fun `typographyOf preserves valid scales for DEFAULT`() {
        assertEquals(Typography, typographyOf(ThemeStyle.DEFAULT))
        ThemeStyle.entries.forEach { preset ->
            val typo = typographyOf(preset)
            assertTrue(typo.headlineMedium.fontSize.value > 0f)
            assertTrue(typo.bodyMedium.fontSize.value > 0f)
            assertTrue(typo.labelSmall.fontSize.value > 0f)
        }
    }
}
