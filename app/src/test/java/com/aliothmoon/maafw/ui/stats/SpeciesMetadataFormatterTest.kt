package com.aliothmoon.maafw.ui.stats

import org.junit.Assert.assertEquals
import org.junit.Test

class SpeciesMetadataFormatterTest {

    @Test
    fun formatsKnownWhereHabitatTimeWeatherAndSeasonsCleanly() {
        assertEquals("Home", SpeciesMetadataFormatter.formatWhere("home"))
        assertEquals("Starsea (Hexia)", SpeciesMetadataFormatter.formatWhere("starsea-hexia"))
        assertEquals("Starsea (Taffeh)", SpeciesMetadataFormatter.formatWhere("starsea-tafa"))
        assertEquals("Starsea (Snow)", SpeciesMetadataFormatter.formatWhere("starsea-snow"))
        assertEquals("-", SpeciesMetadataFormatter.formatWhere("   "))

        assertEquals("Sea", SpeciesMetadataFormatter.formatHabitat("sea"))
        assertEquals("River", SpeciesMetadataFormatter.formatHabitat("river"))
        assertEquals("Highland Lake", SpeciesMetadataFormatter.formatHabitat("highlake"))
        assertEquals("Lowland Lake", SpeciesMetadataFormatter.formatHabitat("lowlake"))
        assertEquals("Waterfall", SpeciesMetadataFormatter.formatHabitat("waterfall"))
        assertEquals("Intertidal", SpeciesMetadataFormatter.formatHabitat("intertidal"))

        assertEquals("All Day", SpeciesMetadataFormatter.formatTime("all"))
        assertEquals("All Day", SpeciesMetadataFormatter.formatTime(""))
        assertEquals("Day", SpeciesMetadataFormatter.formatTime("day"))
        assertEquals("Night", SpeciesMetadataFormatter.formatTime("night"))

        assertEquals("Any Weather", SpeciesMetadataFormatter.formatWeather("all"))
        assertEquals("Rain", SpeciesMetadataFormatter.formatWeather("rain"))
        assertEquals("Snow", SpeciesMetadataFormatter.formatWeather("snow"))

        assertEquals(
            "Spring, Summer, Winter",
            SpeciesMetadataFormatter.formatSeasons(listOf("spring", "summer", "winter")),
        )
    }

    @Test
    fun fallsBackToTitleCaseForUnknownCodesAndFormatsStarsAndSubtitle() {
        assertEquals("Deep Cavern", SpeciesMetadataFormatter.formatHabitat("deep-cavern"))
        assertEquals("Starlight Reef", SpeciesMetadataFormatter.formatWhere("starlight_reef"))

        assertEquals("", SpeciesMetadataFormatter.formatRankStars(0))
        assertEquals("★★★", SpeciesMetadataFormatter.formatRankStars(3))
        assertEquals("★★★★★", SpeciesMetadataFormatter.formatRankStars(9))

        assertEquals(
            "三色錦鯉 · Calico Koi",
            SpeciesMetadataFormatter.formatSubtitle("三色锦鲤", "三色錦鯉", "Calico Koi"),
        )
        assertEquals(
            "Grass Carp",
            SpeciesMetadataFormatter.formatSubtitle("草鱼", "草鱼", "Grass Carp"),
        )
        assertEquals(
            "",
            SpeciesMetadataFormatter.formatSubtitle("Koi", "", "koi"),
        )
    }
}
