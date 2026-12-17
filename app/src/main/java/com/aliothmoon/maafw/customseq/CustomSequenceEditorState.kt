package com.aliothmoon.maafw.customseq

import java.util.concurrent.atomic.AtomicInteger

const val CUSTOM_SEQ_STEPS_OPTION = "CustomSeq_StepsJson"
const val CUSTOM_SEQ_STEPS_FIELD_NAME = "steps_json"

/**
 * 自定义动作序列编辑器的纯状态变换器，独立于 Compose 以便离线 JVM 单测覆盖增删改、复制、排序与校验。
 */
object CustomSequenceEditorMutator {
    private val idCounter = AtomicInteger(1)

    fun nextStepId(existing: List<CustomSequenceStep>, prefix: String = "s"): String {
        val used = existing.mapTo(HashSet()) { it.id }
        var candidate = "$prefix${existing.size + 1}"
        while (candidate in used) {
            candidate = "$prefix${existing.size + idCounter.getAndIncrement()}"
        }
        return candidate
    }

    fun addStep(doc: CustomSequenceDocument, step: CustomSequenceStep): CustomSequenceDocument {
        if (doc.steps.size >= CustomSequenceLimits.MAX_STEPS) return doc
        val ensuredId = if (step.id.isBlank() || doc.steps.any { it.id == step.id }) {
            nextStepId(doc.steps)
        } else {
            step.id
        }
        val normalized = withStepId(step, ensuredId)
        return doc.copy(steps = doc.steps + normalized)
    }

    fun updateStep(
        doc: CustomSequenceDocument,
        index: Int,
        transform: (CustomSequenceStep) -> CustomSequenceStep,
    ): CustomSequenceDocument {
        if (index !in doc.steps.indices) return doc
        val mutable = doc.steps.toMutableList()
        mutable[index] = transform(mutable[index])
        return doc.copy(steps = mutable)
    }

    fun duplicateStep(doc: CustomSequenceDocument, index: Int): CustomSequenceDocument {
        if (index !in doc.steps.indices || doc.steps.size >= CustomSequenceLimits.MAX_STEPS) return doc
        val copy = withStepId(doc.steps[index], nextStepId(doc.steps))
        val mutable = doc.steps.toMutableList()
        mutable.add(index + 1, copy)
        return doc.copy(steps = mutable)
    }

    fun removeStep(doc: CustomSequenceDocument, index: Int): CustomSequenceDocument {
        if (index !in doc.steps.indices) return doc
        val mutable = doc.steps.toMutableList()
        mutable.removeAt(index)
        return doc.copy(steps = mutable)
    }

    fun reorderStep(doc: CustomSequenceDocument, fromIndex: Int, toIndex: Int): CustomSequenceDocument {
        if (fromIndex !in doc.steps.indices || toIndex !in doc.steps.indices || fromIndex == toIndex) {
            return doc
        }
        val mutable = doc.steps.toMutableList()
        val item = mutable.removeAt(fromIndex)
        mutable.add(toIndex, item)
        return doc.copy(steps = mutable)
    }

    fun clearSteps(doc: CustomSequenceDocument): CustomSequenceDocument =
        doc.copy(steps = emptyList())

    /** 对齐上游 #744 默认移动步骤（后退 0.7 秒 -> 向右 1 秒）。 */
    fun defaultPureMovementDocument(): CustomSequenceDocument = CustomSequenceDocument(
        schemaVersion = CustomSequenceLimits.SCHEMA_VERSION,
        name = "",
        steps = listOf(
            CustomSequenceStep.Move("s1", CommonMoveDirection.BACKWARD, 700),
            CustomSequenceStep.Move("s2", CommonMoveDirection.RIGHT, 1000),
        ),
    )

    private fun withStepId(step: CustomSequenceStep, newId: String): CustomSequenceStep = when (step) {
        is CustomSequenceStep.Move -> step.copy(id = newId)
        is CustomSequenceStep.Wait -> step.copy(id = newId)
        is CustomSequenceStep.Tap -> step.copy(id = newId)
        is CustomSequenceStep.OcrTap -> step.copy(id = newId)
    }
}
