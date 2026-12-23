package com.aliothmoon.maafw.ui.flower

import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerFamilyId
import java.io.File
import kotlin.math.abs
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class FlowerWorkbenchIconsTest {

    private fun locateDetailsFile(): File {
        val candidates = listOf(
            File("app/src/main/assets/data/flower_details.json"),
            File("src/main/assets/data/flower_details.json"),
        )
        return candidates.firstOrNull { it.isFile }
            ?: error("flower_details.json not found from ${File(".").absolutePath}")
    }

    @Test
    fun `every flower family resolves a valid base representative color`() {
        for (family in FlowerCatalog.FAMILIES) {
            val repColor = resolveFamilyRepresentativeColor(family)
            val tiers = FlowerCatalog.getFamilyColorTiers(family)
            assertTrue("Representative color must belong to family $family", tiers.any { it.first == repColor })
            val gen = tiers.first { it.first == repColor }.second
            assertEquals("Representative color for $family should be generation 0", 0, gen)
        }
    }

    @Test
    fun `quality tier resolves accurately across all 93 variants from details and fallback`() {
        val details = FlowerCatalog.parseFlowerDetails(locateDetailsFile().readText(Charsets.UTF_8))
        assertEquals(93, details.size)

        val observedTiers = mutableSetOf<FlowerQualityTier>()
        for (family in FlowerCatalog.FAMILIES) {
            for ((color, _) in FlowerCatalog.getFamilyColorTiers(family)) {
                val tier = resolveFlowerQualityTier(family, color, details)
                val expectedRaw = FlowerCatalog.lookupDetail(details, family, color)?.quality
                assertEquals(
                    "Quality mismatch for ${family.id}:${color.id}",
                    expectedRaw,
                    tier.rawKey,
                )
                observedTiers.add(tier)
            }
        }
        assertEquals(
            setOf(
                FlowerQualityTier.COMMON,
                FlowerQualityTier.BLUE,
                FlowerQualityTier.PURPLE,
                FlowerQualityTier.GOLD,
            ),
            observedTiers,
        )

        // 无详情时按代数安全回退，显式 hint 优先于详情表
        assertEquals(
            FlowerQualityTier.COMMON,
            resolveFlowerQualityTier(FlowerFamilyId.DAISY, FlowerColorId.WHITE),
        )
        assertEquals(
            FlowerQualityTier.BLUE,
            resolveFlowerQualityTier(FlowerFamilyId.DAISY, FlowerColorId.PASTEL_PINK),
        )
        assertEquals(
            FlowerQualityTier.PURPLE,
            resolveFlowerQualityTier(FlowerFamilyId.DAISY, FlowerColorId.DEEP_VIOLET),
        )
        assertEquals(
            FlowerQualityTier.GOLD,
            resolveFlowerQualityTier(
                FlowerFamilyId.DAISY,
                FlowerColorId.WHITE,
                details = details,
                qualityHint = "GOLD",
            ),
        )
    }

    @Test
    fun `swatch brush uses gradient for dual-tone flowers and solid color otherwise`() {
        val dualTone = FlowerCatalog.getSwatch(FlowerColorId.STARLACE)
        assertFalse(flowerSwatchBrush(dualTone, alpha = 0.25f) is SolidColor)

        val singleTone = FlowerCatalog.getSwatch(FlowerColorId.YELLOW)
        val brush: Brush = flowerSwatchBrush(singleTone, alpha = 0.25f)
        assertTrue(brush is SolidColor)
    }

    @Test
    fun `desaturated gray preserves alpha and collapses chromatic channels`() {
        val vivid = Color(0xFFDC4545).copy(alpha = 0.6f)
        val gray = vivid.toDesaturatedGray()
        assertEquals(vivid.alpha, gray.alpha, 0.001f)
        assertEquals(gray.red, gray.green, 0.001f)
        assertEquals(gray.green, gray.blue, 0.001f)
        assertTrue(abs(vivid.red - gray.red) > 0.05f)
    }

    @Test
    fun `garden grid border applies dark-surface contrast fallback for low-luminance flowers`() {
        val outline = Color(0xFF938F99)

        // NIGHT_STAR 主色极暗但 accentHex (0xFF80B6FF) 高亮，暗色主题应选用高亮度 accentHex
        val nightStarSwatch = FlowerCatalog.getSwatch(FlowerColorId.NIGHT_STAR)
        val nightStarDarkBorder = resolveGardenSwatchBorderColor(
            swatch = nightStarSwatch,
            isDarkSurface = true,
            outlineColor = outline,
        )
        assertEquals(Color(nightStarSwatch.accentHex!!).copy(alpha = 0.78f), nightStarDarkBorder)

        // BLACK_VELVET 主色与 accentHex 亮度均偏低，暗色主题应回退至 outline.copy(alpha = 0.65f)
        val blackVelvetSwatch = FlowerCatalog.getSwatch(FlowerColorId.BLACK_VELVET)
        val blackVelvetDarkBorder = resolveGardenSwatchBorderColor(
            swatch = blackVelvetSwatch,
            isDarkSurface = true,
            outlineColor = outline,
        )
        assertEquals(outline.copy(alpha = 0.65f), blackVelvetDarkBorder)

        // 亮色主题保留原有主色边框
        val blackVelvetLightBorder = resolveGardenSwatchBorderColor(
            swatch = blackVelvetSwatch,
            isDarkSurface = false,
            outlineColor = outline,
        )
        assertEquals(Color(blackVelvetSwatch.bgHex).copy(alpha = 0.72f), blackVelvetLightBorder)

        // 极亮白花仍回退至 outline.copy(alpha = 0.55f)
        val whiteSwatch = FlowerCatalog.getSwatch(FlowerColorId.WHITE)
        assertEquals(
            outline.copy(alpha = 0.55f),
            resolveGardenSwatchBorderColor(whiteSwatch, isDarkSurface = false, outlineColor = outline),
        )
    }
}
