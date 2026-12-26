package com.aliothmoon.maafw.blueprint

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

class BlueprintValidationGatesTest {

    private fun makeBlueprint(targets: List<BlueprintTarget>): BlueprintDocument = BlueprintDocument(
        schemaVersion = BlueprintContractConstants.SCHEMA_VERSION,
        blueprintId = "bp_kt03_test",
        revision = 1,
        templateMapKey = "2_10000031",
        coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
        metersPerCell = 2.0,
        scope = listOf(GridRect(gx = 0, gz = 0, width = 8, height = 8)),
        targets = targets,
    )

    @Test
    fun `three compatible terrain targets on same cell pass validation`() {
        val bp = makeBlueprint(
            listOf(
                BlueprintTarget(
                    id = "t1",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 1,
                    gz = 1,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 2),
                ),
                BlueprintTarget(
                    id = "t2",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 1,
                    gz = 1,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(waterPresent = true),
                ),
                BlueprintTarget(
                    id = "t3",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 1,
                    gz = 1,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(terrainTag = "grass"),
                ),
            ),
        )
        val result = BlueprintValidator.validate(bp)
        assertTrue("Expected compatible 3-target cell to pass: ${result.issues}", result.valid)
    }

    @Test
    fun `third terrain target conflicting with second on same cell is reported without throwing`() {
        val bp = makeBlueprint(
            listOf(
                BlueprintTarget(
                    id = "t1",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 2,
                    gz = 2,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 1),
                ),
                BlueprintTarget(
                    id = "t2",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 2,
                    gz = 2,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(waterPresent = true),
                ),
                BlueprintTarget(
                    id = "t3",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 2,
                    gz = 2,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(waterPresent = false),
                ),
            ),
        )
        val result = BlueprintValidator.validate(bp)
        assertFalse(result.valid)
        assertTrue(
            "Expected CONFLICTING_TARGET_OVERLAP between t3 and t2, got ${result.issues}",
            result.issues.any {
                it.code == BlueprintValidationErrorCode.CONFLICTING_TARGET_OVERLAP &&
                    it.targetId == "t3" &&
                    it.message.contains("t2")
            },
        )
    }

    @Test
    fun `terrain target with object-only property reports issue instead of throwing`() {
        val bp = makeBlueprint(
            listOf(
                BlueprintTarget(
                    id = "t_bad_terrain",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 0,
                    gz = 0,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 1, catalogId = "chair_01", rotationDeg = 90),
                ),
            ),
        )
        val result = BlueprintValidator.validate(bp)
        assertFalse(result.valid)
        assertTrue(
            result.issues.any {
                it.code == BlueprintValidationErrorCode.INVALID_TARGET_PROPERTY_FOR_KIND &&
                    it.targetId == "t_bad_terrain"
            },
        )
    }

    @Test
    fun `object target with terrain-only property reports issue instead of throwing`() {
        val bp = makeBlueprint(
            listOf(
                BlueprintTarget(
                    id = "o_bad_object",
                    kind = BlueprintContractConstants.TARGET_KIND_OBJECT,
                    gx = 3,
                    gz = 3,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(catalogId = "lamp_01", waterPresent = false),
                ),
            ),
        )
        val result = BlueprintValidator.validate(bp)
        assertFalse(result.valid)
        assertTrue(
            result.issues.any {
                it.code == BlueprintValidationErrorCode.INVALID_TARGET_PROPERTY_FOR_KIND &&
                    it.targetId == "o_bad_object"
            },
        )
    }

    @Test
    fun `gridRect 32-bit signed overflow is rejected by validator and never wraps negative`() {
        val overflowRect = GridRect(gx = 2_147_483_640, gz = 0, width = 20, height = 10)
        assertFalse(overflowRect.hasValidBounds())
        assertEquals(2_147_483_660L, overflowRect.gxMaxExclusiveLong)
        // 64 位 contains 不因 32 位绕回漏判 KEEP 保护区
        assertTrue(overflowRect.contains(WorldCell(2_147_483_645, 5)))
        assertFalse(overflowRect.contains(WorldCell(2_147_483_639, 5)))
        try {
            overflowRect.cells()
            fail("Overflowing GridRect.cells() must throw instead of silently returning empty")
        } catch (_: IllegalArgumentException) {
            // expected
        }

        val bpWithOverflowProtected = makeBlueprint(emptyList()).copy(
            protectedZones = listOf(overflowRect),
        )
        val protRes = BlueprintValidator.validate(bpWithOverflowProtected, gridSpec = null)
        assertFalse(protRes.valid)
        assertTrue(protRes.issues.any { it.code == BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS })

        val bpWithOverflowTarget = makeBlueprint(
            listOf(
                BlueprintTarget(
                    id = "t_overflow",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 2_147_483_640,
                    gz = 0,
                    width = 20,
                    height = 2,
                    set = BlueprintTargetSet(buildLevel = 1),
                ),
            ),
        )
        val targetRes = BlueprintValidator.validate(bpWithOverflowTarget, gridSpec = null)
        assertFalse(targetRes.valid)
        assertTrue(
            targetRes.issues.any {
                it.code == BlueprintValidationErrorCode.COORDINATE_OUT_OF_BOUNDS && it.targetId == "t_overflow"
            },
        )
    }

    @Test
    fun `protected zones union area caps oversized zones without OOM while permitting island-scale zones`() {
        // 精确去重重叠保护区面积：100 + 100 - 25 = 175
        assertEquals(
            175L,
            GridRect.unionAreaLong(
                listOf(
                    GridRect(0, 0, 10, 10),
                    GridRect(5, 5, 10, 10),
                ),
            ),
        )

        // 1000 x 1000 = 1_000_000 格 > MAX_TOTAL_PROTECTED_CELLS，必须在不分配单格的前提下毫秒拦截
        val hugeProtectedBp = makeBlueprint(emptyList()).copy(
            protectedZones = listOf(GridRect(0, 0, 1_000, 1_000)),
        )
        val hugeRes = BlueprintValidator.validate(hugeProtectedBp, gridSpec = null)
        assertFalse(hugeRes.valid)
        assertTrue(hugeRes.issues.any { it.code == BlueprintValidationErrorCode.INVALID_RECT_DIMENSIONS })

        // 合法扩图整岛规模保护区（272 x 208 = 56_576 <= 200_000）必须保持通过
        val islandProtectedBp = makeBlueprint(emptyList()).copy(
            scope = listOf(GridRect(0, 0, 272, 208)),
            protectedZones = listOf(GridRect(0, 0, 272, 208)),
        )
        val islandRes = BlueprintValidator.validate(islandProtectedBp, gridSpec = null)
        assertTrue("Expected island-scale protected zone to pass: ${islandRes.issues}", islandRes.valid)
    }
}
