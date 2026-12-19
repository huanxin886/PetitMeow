package com.aliothmoon.maafw.theme

import androidx.compose.animation.core.TweenSpec
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.unit.dp
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File
import kotlin.math.max
import kotlin.math.min

class ThemeStyleTokensTest {

    private fun contrastRatio(a: Color, b: Color): Float {
        val l1 = a.luminance()
        val l2 = b.luminance()
        return (max(l1, l2) + 0.05f) / (min(l1, l2) + 0.05f)
    }

    @Test
    fun `four canonical ThemeStyle entries exist including WARM_PAPER and CUSTOM`() {
        assertEquals(
            listOf(ThemeStyle.DEFAULT, ThemeStyle.ARC, ThemeStyle.WARM_PAPER, ThemeStyle.CUSTOM),
            ThemeStyle.entries,
        )
        assertEquals("DEFAULT", ThemeStyle.DEFAULT.name)
        assertEquals("ARC", ThemeStyle.ARC.name)
        assertEquals("WARM_PAPER", ThemeStyle.WARM_PAPER.name)
        assertEquals("CUSTOM", ThemeStyle.CUSTOM.name)
    }

    @Test
    fun `CustomThemeConfig encode decode roundtrip preserves values and clamps bounds`() {
        val raw = CustomThemeConfig(
            primaryHex = "e11d48",
            accentHex = "#06b6d4",
            lightBackgroundHex = "#F4F7FB",
            darkBackgroundHex = "#0F141D",
            cardCornerRadiusDp = 99,
            flatLedgerSurface = true,
            cardBorderAlphaPct = -10,
            tabularNumbers = false,
        )
        val decoded = CustomThemeConfig.decode(raw.encode())
        assertEquals("#E11D48", decoded.primaryHex)
        assertEquals("#06B6D4", decoded.accentHex)
        assertEquals("#F4F7FB", decoded.lightBackgroundHex)
        assertEquals("#0F141D", decoded.darkBackgroundHex)
        assertEquals(CustomThemeConfig.MAX_CORNER_DP, decoded.cardCornerRadiusDp)
        assertTrue(decoded.flatLedgerSurface)
        assertEquals(0, decoded.cardBorderAlphaPct)
        assertFalse(decoded.tabularNumbers)
    }

    @Test
    fun `production sources contain zero retired theme style enum literals`() {
        val retiredTokens = listOf(
            "SEMI" + "_DESIGN",
            "APPLE" + "_HIG",
            "MATERIAL" + "_EXPRESSIVE",
            "LINEAR" + "_STUDIO",
        )
        val sourceRoot = File("src/main/java/com/aliothmoon/maafw")
        assertTrue("Expected production source root to exist", sourceRoot.isDirectory)
        val offenders = sourceRoot.walkTopDown()
            .filter { it.isFile && it.extension == "kt" }
            .flatMap { file ->
                val text = file.readText(Charsets.UTF_8)
                retiredTokens.filter { it in text }.map { "${file.name}:$it" }
            }
            .toList()
        assertEquals("Retired style enum literals must never appear in production code", emptyList<String>(), offenders)
    }

    @Test
    fun `colorSchemeOf yields distinct schemes and primaries for DEFAULT and ARC across all three modes`() {
        fun signature(s: androidx.compose.material3.ColorScheme) = listOf(
            s.primary,
            s.primaryContainer,
            s.background,
            s.surface,
            s.surfaceContainer,
            s.outline,
        )
        val lightSchemes = ThemeStyle.entries.map { colorSchemeOf(it, dark = false) }
        val darkSchemes = ThemeStyle.entries.map { colorSchemeOf(it, dark = true) }
        val pureDarkSchemes = ThemeStyle.entries.map { colorSchemeOf(it, dark = true, pureBlack = true) }

        assertEquals(ThemeStyle.entries.size, lightSchemes.map(::signature).toSet().size)
        assertEquals(ThemeStyle.entries.size, darkSchemes.map(::signature).toSet().size)
        assertEquals(ThemeStyle.entries.size, pureDarkSchemes.map(::signature).toSet().size)
        assertEquals(ThemeStyle.entries.size, lightSchemes.map { it.primary }.toSet().size)
        assertEquals(ThemeStyle.entries.size, darkSchemes.map { it.primary }.toSet().size)
        assertEquals(ThemeStyle.entries.size, pureDarkSchemes.map { it.primary }.toSet().size)
    }

    @Test
    fun `DEFAULT style retains original warm stone and cobalt contract without regression`() {
        val tokens = styleTokensOf(ThemeStyle.DEFAULT)
        assertEquals(MaaSurfacePhilosophy.CLASSIC_CARDS, tokens.surfacePhilosophy)
        assertFalse(tokens.isArcFlatLedger)
        assertEquals(MaaNavBarStyle.CLASSIC_FLAT, tokens.navBarStyle)
        assertEquals(1.dp, tokens.cardElevation)
        assertEquals(12.dp, tokens.radii.card)
        assertEquals(10.dp, tokens.radii.button)
        assertEquals(16.dp, tokens.layout.pageHorizontalPadding)
        assertEquals(12.dp, tokens.layout.sectionSpacing)
        assertFalse(tokens.useTonalElevationOnly)
        assertFalse(tokens.useTabularFigures)
        assertEquals(Typography, typographyOf(ThemeStyle.DEFAULT))

        val light = colorSchemeOf(ThemeStyle.DEFAULT, dark = false)
        val dark = colorSchemeOf(ThemeStyle.DEFAULT, dark = true)
        assertEquals(Color(0xFFFAF9F6), light.background)
        assertEquals(Color(0xFF2563EB), light.primary)
        assertEquals(Color(0xFF121212), dark.background)
        assertEquals(Color(0xFF3B82F6), dark.primary)
    }

    @Test
    fun `ARC style meets WCAG AA contrast across light, dark, and pure dark modes`() {
        val light = colorSchemeOf(ThemeStyle.ARC, dark = false)
        val dark = colorSchemeOf(ThemeStyle.ARC, dark = true)
        val pureDark = colorSchemeOf(ThemeStyle.ARC, dark = true, pureBlack = true)
        val lightPalette = paletteOf(ThemeStyle.ARC, dark = false)
        val darkPalette = paletteOf(ThemeStyle.ARC, dark = true)

        assertTrue("ArcLight text/bg >= 4.5", contrastRatio(light.onBackground, light.background) >= 4.5f)
        assertTrue("ArcLight text/surfaceContainer >= 4.5", contrastRatio(light.onSurface, light.surfaceContainer) >= 4.5f)
        assertTrue("ArcLight text2/bg >= 4.5", contrastRatio(light.onSurfaceVariant, light.background) >= 4.5f)
        assertTrue("ArcLight text2/surfaceContainer >= 4.5", contrastRatio(light.onSurfaceVariant, light.surfaceContainer) >= 4.5f)
        assertTrue("ArcLight primary/onPrimary >= 4.5", contrastRatio(light.onPrimary, light.primary) >= 4.5f)
        assertTrue("ArcLight primary/bg >= 4.5", contrastRatio(light.primary, light.background) >= 4.5f)
        assertTrue("ArcLight onPrimaryContainer/primaryContainer >= 4.5", contrastRatio(light.onPrimaryContainer, light.primaryContainer) >= 4.5f)
        assertTrue("ArcLight error/bg >= 4.5", contrastRatio(light.error, light.background) >= 4.5f)
        assertTrue("ArcLight success >= 4.5", contrastRatio(lightPalette.success.content, lightPalette.success.container) >= 4.5f)
        assertTrue("ArcLight warning >= 4.5", contrastRatio(lightPalette.warning.content, lightPalette.warning.container) >= 4.5f)
        assertTrue("ArcLight info >= 4.5", contrastRatio(lightPalette.info.content, lightPalette.info.container) >= 4.5f)

        assertTrue("ArcDark text/bg >= 4.5", contrastRatio(dark.onBackground, dark.background) >= 4.5f)
        assertTrue("ArcDark text/surface >= 4.5", contrastRatio(dark.onSurface, dark.surface) >= 4.5f)
        assertTrue("ArcDark text2/bg >= 4.5", contrastRatio(dark.onSurfaceVariant, dark.background) >= 4.5f)
        assertTrue("ArcDark text2/surface >= 4.5", contrastRatio(dark.onSurfaceVariant, dark.surface) >= 4.5f)
        assertTrue("ArcDark primary/onPrimary >= 4.5", contrastRatio(dark.onPrimary, dark.primary) >= 4.5f)
        assertTrue("ArcDark onPrimaryContainer/primaryContainer >= 4.5", contrastRatio(dark.onPrimaryContainer, dark.primaryContainer) >= 4.5f)
        assertTrue("ArcDark onPrimaryContainer/bg >= 4.5", contrastRatio(dark.onPrimaryContainer, dark.background) >= 4.5f)
        assertTrue("ArcDark onErrorContainer/errorContainer >= 4.5", contrastRatio(dark.onErrorContainer, dark.errorContainer) >= 4.5f)
        assertTrue("ArcDark success >= 4.5", contrastRatio(darkPalette.success.content, darkPalette.success.container) >= 4.5f)
        assertTrue("ArcDark warning >= 4.5", contrastRatio(darkPalette.warning.content, darkPalette.warning.container) >= 4.5f)
        assertTrue("ArcDark info >= 4.5", contrastRatio(darkPalette.info.content, darkPalette.info.container) >= 4.5f)

        assertTrue("ArcPureDark text/bg >= 4.5", contrastRatio(pureDark.onBackground, pureDark.background) >= 4.5f)
        assertTrue("ArcPureDark text/surfaceContainer >= 4.5", contrastRatio(pureDark.onSurface, pureDark.surfaceContainer) >= 4.5f)
        assertTrue("ArcPureDark text2/surfaceContainer >= 4.5", contrastRatio(pureDark.onSurfaceVariant, pureDark.surfaceContainer) >= 4.5f)
        assertTrue("ArcPureDark onPrimaryContainer/primaryContainer >= 4.5", contrastRatio(pureDark.onPrimaryContainer, pureDark.primaryContainer) >= 4.5f)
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
            if (tokens.useTonalElevationOnly) {
                assertNotEquals(
                    "Tonal-only card fill must not melt into pure black for $style",
                    Color.Black,
                    cardContainerColorOf(pureDark, tokens),
                )
            }
        }
    }

    @Test
    fun `cardBorderOf and cardContainerColorOf enforce tonal borderless ARC cards with glass and pureDark fallback`() {
        ThemeStyle.entries.forEach { style ->
            val tokens = styleTokensOf(style)
            val light = colorSchemeOf(style, dark = false)
            val dark = colorSchemeOf(style, dark = true)
            if (tokens.useTonalElevationOnly) {
                assertNull("Expected borderless light card for $style", cardBorderOf(light, tokens))
                assertNull("Expected borderless dark card for $style", cardBorderOf(dark, tokens))
                assertNotNull("Expected glass fallback border for $style", cardBorderOf(light.toGlass(), tokens))
                assertNotEquals(
                    "Borderless light card fill must differ from background for $style",
                    light.background,
                    cardContainerColorOf(light, tokens),
                )
                assertNotEquals(
                    "Borderless dark card fill must differ from background for $style",
                    dark.background,
                    cardContainerColorOf(dark, tokens),
                )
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
    fun `styleTokensOf exposes valid geometry, ARC flat-ledger layout metrics, and zero-bounce motion bounds`() {
        ThemeStyle.entries.forEach { style ->
            val tokens = styleTokensOf(style)
            assertTrue("card radius > 0 for $style", tokens.radii.card > 0.dp)
            assertTrue("button radius > 0 for $style", tokens.radii.button > 0.dp)
            assertTrue("inner radius > 0 for $style", tokens.radii.inner > 0.dp)
            assertTrue("segment radius > 0 for $style", tokens.radii.segment > 0.dp)
            assertTrue("large radius > 0 for $style", tokens.radii.large > 0.dp)
            assertTrue("navPill radius > 0 for $style", tokens.radii.navPill > 0.dp)
            assertTrue("pageHorizontalPadding > 0 for $style", tokens.layout.pageHorizontalPadding > 0.dp)
            assertTrue("cardPaddingHorizontal > 0 for $style", tokens.cardPaddingHorizontal > 0.dp)
            assertTrue("cardPaddingVertical > 0 for $style", tokens.cardPaddingVertical > 0.dp)
            assertTrue("sectionSpacing > 0 for $style", tokens.sectionSpacing > 0.dp)
            assertTrue("pressScale out of range for $style: ${tokens.pressScale}", tokens.pressScale in 0.94f..1.0f)
            assertEquals("Critical damping 1.0f required for $style", 1.0f, tokens.springDamping, 0.0001f)
            assertTrue("springStiffness > 0 for $style", tokens.springStiffness > 0f)
            assertFalse("Background tool must disable stagger entrance for $style", tokens.motion.enableStaggerEntrance)

            val spring = MaaMotion.styleSpring<Float>(tokens)
            assertEquals(tokens.springDamping, spring.dampingRatio, 0.0001f)
            assertEquals(tokens.springStiffness, spring.stiffness, 0.0001f)
        }

        val arc = styleTokensOf(ThemeStyle.ARC)
        assertEquals(MaaSurfacePhilosophy.ARC_FLAT_LEDGER, arc.surfacePhilosophy)
        assertTrue(arc.isArcFlatLedger)
        assertEquals(MaaNavBarStyle.ARC_RAIL, arc.navBarStyle)
        assertEquals(0.dp, arc.cardElevation)
        assertEquals(0.dp, arc.cardBorderWidth)
        assertTrue(arc.useTonalElevationOnly)
        assertTrue(arc.useTabularFigures)
        assertEquals(20.dp, arc.layout.pageHorizontalPadding)
        assertEquals(20.dp, arc.layout.sectionSpacing)
        assertEquals(0.5.dp, arc.layout.hairlineThickness)
        assertEquals(12f, arc.layout.minInlineLabelSp, 0.001f)
        assertEquals(100, arc.motion.pressDurationMs)
        assertEquals(200, arc.motion.enterDurationMs)
        assertEquals(140, arc.motion.exitDurationMs)
        assertEquals(1.0f, arc.motion.springDamping, 0.0001f)
        assertEquals(460f, arc.motion.springStiffness, 0.0001f)
        assertEquals(0.85f, arc.motion.gestureSpringDamping, 0.0001f)
        assertEquals(400f, arc.motion.gestureSpringStiffness, 0.0001f)
    }

    @Test
    fun `MaaMotion respects LocalReduceMotion degradation and keeps single ANIMATOR_DURATION_SCALE source`() {
        val arc = styleTokensOf(ThemeStyle.ARC)
        val pressSpec = MaaMotion.stylePress<Float>(arc) as TweenSpec<Float>
        val enterSpec = MaaMotion.styleEnter<Float>(arc, reduceMotion = false) as TweenSpec<Float>
        val exitSpec = MaaMotion.styleExit<Float>(arc, reduceMotion = false) as TweenSpec<Float>
        val reducedEnter = MaaMotion.styleEnter<Float>(arc, reduceMotion = true) as TweenSpec<Float>
        val reducedExit = MaaMotion.styleExit<Float>(arc, reduceMotion = true) as TweenSpec<Float>
        val reducedFade = MaaMotion.reduceMotionFade<Float>() as TweenSpec<Float>

        assertEquals(100, pressSpec.durationMillis)
        assertEquals(200, enterSpec.durationMillis)
        assertEquals(140, exitSpec.durationMillis)
        assertEquals(MaaMotion.REDUCE_MOTION_FADE_MS, reducedEnter.durationMillis)
        assertEquals(MaaMotion.REDUCE_MOTION_FADE_MS, reducedExit.durationMillis)
        assertEquals(140, reducedFade.durationMillis)

        // Ensure ANIMATOR_DURATION_SCALE lookup is centralized in theme/Motion.kt only
        val filesReadingScale = File("src/main/java/com/aliothmoon/maafw").walkTopDown()
            .filter { it.isFile && it.extension == "kt" }
            .filter { "ANIMATOR_DURATION_SCALE" in it.readText(Charsets.UTF_8) }
            .map { it.name }
            .toList()
        assertEquals(listOf("Motion.kt"), filesReadingScale)
    }

    @Test
    fun `parseThemeStyle accepts DEFAULT, ARC, and WARM_PAPER and falls back unknown values to DEFAULT without throwing`() {
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("DEFAULT"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("  DEFAULT  "))
        assertEquals(ThemeStyle.ARC, parseThemeStyle("ARC"))
        assertEquals(ThemeStyle.ARC, parseThemeStyle("  ARC  "))
        assertEquals(ThemeStyle.WARM_PAPER, parseThemeStyle("WARM_PAPER"))
        assertEquals(ThemeStyle.WARM_PAPER, parseThemeStyle("  WARM_PAPER  "))

        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle(""))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("   "))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("UNKNOWN_STYLE"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("RETIRED_PRESET"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("arc"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("default"))
        assertEquals(ThemeStyle.DEFAULT, parseThemeStyle("warm_paper"))
    }

    @Test
    fun `WARM_PAPER style provides layered tokens, tabular figures, and legible contrast`() {
        val tokens = styleTokensOf(ThemeStyle.WARM_PAPER)
        assertEquals(MaaSurfacePhilosophy.CLASSIC_CARDS, tokens.surfacePhilosophy)
        assertFalse(tokens.isArcFlatLedger)
        assertEquals(MaaNavBarStyle.CLASSIC_FLAT, tokens.navBarStyle)
        assertEquals(16.dp, tokens.radii.card)
        assertEquals(12.dp, tokens.radii.button)
        assertTrue(tokens.useTabularFigures)
        assertTrue(tokens.showSheetHandle)

        val light = colorSchemeOf(ThemeStyle.WARM_PAPER, dark = false)
        val dark = colorSchemeOf(ThemeStyle.WARM_PAPER, dark = true)
        assertTrue("WarmPaperLight text/bg >= 4.5", contrastRatio(light.onBackground, light.background) >= 4.5f)
        assertTrue("WarmPaperDark text/bg >= 4.5", contrastRatio(dark.onBackground, dark.background) >= 4.5f)
        assertEquals("tnum", typographyOf(ThemeStyle.WARM_PAPER).bodyMedium.fontFeatureSettings)
    }

    @Test
    fun `typographyOf enables tabular figures and 12sp readability floor for ARC without adding a third font`() {
        val arc = typographyOf(ThemeStyle.ARC)
        val allStyles = listOf(
            arc.displayLarge,
            arc.displayMedium,
            arc.displaySmall,
            arc.headlineLarge,
            arc.headlineMedium,
            arc.headlineSmall,
            arc.titleLarge,
            arc.titleMedium,
            arc.titleSmall,
            arc.bodyLarge,
            arc.bodyMedium,
            arc.bodySmall,
            arc.labelLarge,
            arc.labelMedium,
            arc.labelSmall,
        )
        allStyles.forEach { style ->
            assertEquals("tnum", style.fontFeatureSettings)
            assertEquals(FontFamily.Default, style.fontFamily)
            assertTrue("ARC typography floor must be >= 12sp, got ${style.fontSize}", style.fontSize.value >= 12f)
        }
        assertEquals(24f, arc.headlineMedium.fontSize.value, 0.001f)
        assertEquals(13f, arc.bodySmall.fontSize.value, 0.001f)
        assertEquals(12f, arc.labelSmall.fontSize.value, 0.001f)

        assertEquals(Typography, typographyOf(ThemeStyle.DEFAULT))
    }
}
