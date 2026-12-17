package com.aliothmoon.maafw.blueprint

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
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
}
