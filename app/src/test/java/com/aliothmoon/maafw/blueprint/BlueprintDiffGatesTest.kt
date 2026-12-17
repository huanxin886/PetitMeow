package com.aliothmoon.maafw.blueprint

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class BlueprintDiffGatesTest {

    private val defaultSpec = GridSpec.defaultSample()

    private fun makeObjectBlueprint(): BlueprintDocument = BlueprintDocument(
        schemaVersion = BlueprintContractConstants.SCHEMA_VERSION,
        blueprintId = "bp_diff_gates",
        revision = 1,
        templateMapKey = "2_10000031",
        coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
        metersPerCell = defaultSpec.metersPerCell,
        scope = listOf(GridRect(gx = 410, gz = 195, width = 5, height = 5)),
        targets = listOf(
            BlueprintTarget(
                id = "obj_1",
                kind = BlueprintContractConstants.TARGET_KIND_OBJECT,
                gx = 412,
                gz = 197,
                width = 1,
                height = 1,
                set = BlueprintTargetSet(catalogId = "lamp_post", rotationDeg = 90),
            ),
        ),
    )

    private val binding = IslandBlueprintBinding(
        accountKey = "acct_01",
        islandInstanceId = "island_A",
        templateMapKey = "2_10000031",
        blueprintId = "bp_diff_gates",
        revision = 1,
        boundAtMs = 100L,
    )

    private fun makeSnapshot(
        id: String,
        capturedAtMs: Long,
        gridSpec: GridSpec = defaultSpec,
        layers: Map<BlueprintLayerKind, LayerEvidence>,
        objects: List<ObservedObjectInstance> = emptyList(),
    ): BlueprintWorldSnapshot = BlueprintWorldSnapshot(
        snapshotId = id,
        accountKey = "acct_01",
        islandInstanceId = "island_A",
        templateMapKey = "2_10000031",
        gameVersion = "1.0.0",
        coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
        gridSpec = gridSpec,
        capturedAtMs = capturedAtMs,
        navVersionId = "979558961",
        manifestConsistent = true,
        layers = layers,
        objects = objects,
    )

    // ---- KT-01: MISSING objects layer vs KNOWN_EMPTY ----

    @Test
    fun `KT-01 missing objects layer entry marks object target UNKNOWN and records MISSING_REQUIRED_LAYER`() {
        val bp = makeObjectBlueprint()
        val s0 = makeSnapshot("s0", 1_000L, layers = emptyMap())
        val s1 = makeSnapshot("s1", 2_000L, layers = emptyMap())

        val report = ObservationDiffEngine.evaluate(bp, binding, s0, s1)
        assertEquals(TargetProgressState.UNKNOWN, report.objectTargetDiffs.single().state)
        assertTrue(DiffFailureCategory.MISSING_REQUIRED_LAYER in report.failureCategories)
        assertTrue(report.actionablePendingTargetIds.isEmpty())
    }

    @Test
    fun `KT-01 KNOWN_EMPTY objects layer marks unplaced object target PENDING and actionable`() {
        val bp = makeObjectBlueprint()
        val knownEmpty = mapOf(
            BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.KNOWN_EMPTY),
        )
        val s0 = makeSnapshot("s0", 1_000L, layers = knownEmpty)
        val s1 = makeSnapshot("s1", 2_000L, layers = knownEmpty)

        val report = ObservationDiffEngine.evaluate(bp, binding, s0, s1)
        assertEquals(TargetProgressState.PENDING, report.objectTargetDiffs.single().state)
        assertFalse(DiffFailureCategory.MISSING_REQUIRED_LAYER in report.failureCategories)
        assertEquals(listOf("obj_1"), report.actionablePendingTargetIds)
    }

    // ---- KT-02: baseline-satisfied object regressing in place ----

    @Test
    fun `KT-02 baseline-satisfied object regressing in place pauses batch with CONFLICT instead of MISPLACED`() {
        val bp = makeObjectBlueprint()
        val present = mapOf(
            BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.PRESENT),
        )
        val cell = WorldCell(412, 197)
        val s0 = makeSnapshot(
            "s0",
            1_000L,
            layers = present,
            objects = listOf(ObservedObjectInstance("inst_1", "lamp_post", cell, setOf(cell), rotationDeg = 90)),
        )
        val s1 = makeSnapshot(
            "s1",
            2_000L,
            layers = present,
            objects = listOf(ObservedObjectInstance("inst_1", "lamp_post", cell, setOf(cell), rotationDeg = 180)),
        )

        val report = ObservationDiffEngine.evaluate(bp, binding, s0, s1)
        assertEquals(TargetProgressState.CONFLICT, report.objectTargetDiffs.single().state)
        assertTrue(report.executionPaused)
        assertTrue(DiffFailureCategory.BASELINE_SATISFIED_REGRESSED in report.failureCategories)
        assertTrue(report.conflicts.any { it.kind == ConflictKind.BASELINE_SATISFIED_BROKEN && it.targetId == "obj_1" })
        assertTrue(report.actionablePendingTargetIds.isEmpty())
    }

    @Test
    fun `KT-02 newly placed wrong-rotation object when baseline was empty remains MISPLACED`() {
        val bp = makeObjectBlueprint()
        val present = mapOf(
            BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.PRESENT),
        )
        val cell = WorldCell(412, 197)
        val s0 = makeSnapshot("s0", 1_000L, layers = present, objects = emptyList())
        val s1 = makeSnapshot(
            "s1",
            2_000L,
            layers = present,
            objects = listOf(ObservedObjectInstance("inst_1", "lamp_post", cell, setOf(cell), rotationDeg = 180)),
        )

        val report = ObservationDiffEngine.evaluate(bp, binding, s0, s1)
        assertEquals(TargetProgressState.MISPLACED, report.objectTargetDiffs.single().state)
        assertFalse(report.executionPaused)
    }

    // ---- KT-04: baseline vs current gridSpec origin & metersPerCell ----

    @Test
    fun `KT-04 mismatched gridSpec origin between baseline and current pauses execution`() {
        val bp = makeObjectBlueprint()
        val present = mapOf(
            BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.KNOWN_EMPTY),
        )
        val shiftedSpec = defaultSpec.copy(originGx = defaultSpec.originGx + 1)
        val s0 = makeSnapshot("s0", 1_000L, gridSpec = defaultSpec, layers = present)
        val s1 = makeSnapshot("s1", 2_000L, gridSpec = shiftedSpec, layers = present)

        val report = ObservationDiffEngine.evaluate(bp, binding, s0, s1)
        assertTrue(report.executionPaused)
        assertTrue(DiffFailureCategory.COORDINATE_VERSION_MISMATCH in report.failureCategories)
        assertEquals(TargetProgressState.UNKNOWN, report.objectTargetDiffs.single().state)
        assertTrue(report.actionablePendingTargetIds.isEmpty())
    }

    @Test
    fun `KT-04 mismatched metersPerCell between baseline and current pauses execution`() {
        val bp = makeObjectBlueprint()
        val present = mapOf(
            BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.KNOWN_EMPTY),
        )
        val differentMetersSpec = defaultSpec.copy(metersPerCell = defaultSpec.metersPerCell + 0.1)
        val s0 = makeSnapshot("s0", 1_000L, gridSpec = differentMetersSpec, layers = present)
        val s1 = makeSnapshot("s1", 2_000L, gridSpec = defaultSpec, layers = present)

        val report = ObservationDiffEngine.evaluate(bp, binding, s0, s1)
        assertTrue(report.executionPaused)
        assertTrue(DiffFailureCategory.COORDINATE_VERSION_MISMATCH in report.failureCategories)
    }
}
