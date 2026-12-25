package com.aliothmoon.maafw.bazaar

/**
 * 梗力收购故事队列选择动作（语义严格对齐上游 #1523 `modules/storyAuction/core/queue.ts`）。
 */
enum class StorySelectionAction {
    NEXT,
    PREVIOUS,
    REPEAT,
}

/** 梗力收购会话阶段（与上游 `types.ts` 对齐）。 */
enum class StoryAuctionPhase {
    IDLE,
    RUNNING,
    PAUSED,
    DONE,
}

/** 单句短评参考长度评估（10–16 字符为推荐区间，仅提示不截断用户输入）。 */
enum class StoryLineLengthStatus {
    TOO_SHORT,
    IDEAL,
    OVER_RECOMMENDED,
}

data class SelectedStory(
    /** 1-based 进度位置（与上游 `selectStory` 返回的 `position` 一致）。 */
    val position: Int,
    val text: String,
)

data class StoryAuctionState(
    val draft: String = "",
    val lines: List<String> = emptyList(),
    /** 已成功复制的条目游标（0 表示尚未开始，[lines.size] 表示已全部复制完）。 */
    val cursor: Int = 0,
    val phase: StoryAuctionPhase = StoryAuctionPhase.IDLE,
    val lastCopiedText: String? = null,
) {
    val totalLines: Int get() = lines.size
    val remainingLines: Int get() = (lines.size - cursor).coerceAtLeast(0)
    val currentLineText: String? get() = if (cursor in 1..lines.size) lines[cursor - 1] else null
    val nextLineText: String? get() = if (cursor in 0 until lines.size) lines[cursor] else null
    val progressFraction: Float
        get() = if (lines.isEmpty()) 0f else (cursor.toFloat() / lines.size.toFloat()).coerceIn(0f, 1f)
}

/**
 * 梗力收购故事解析、队列游标与纯状态机引擎（零联网、仅会话驻留）。
 */
object StoryAuctionEngine {
    const val RECOMMENDED_MIN_CHARS = 10
    const val RECOMMENDED_MAX_CHARS = 16
    private val LINE_BREAK_REGEX = Regex("\\r\\n?|\\n")

    /** 解析多行故事文本：按换行拆分、去除首尾空白、跳过空行，严格保留顺序与重复行。 */
    fun parseStories(input: String): List<String> =
        input.split(LINE_BREAK_REGEX)
            .map { it.trim() }
            .filter { it.isNotEmpty() }

    /**
     * 按 [action] 计算候选故事（只读查询不消费游标）：
     * - `NEXT` -> `cursor + 1`
     * - `PREVIOUS` -> `cursor - 1`
     * - `REPEAT` -> `cursor`
     * 越界时返回 null。
     */
    fun selectStory(
        lines: List<String>,
        cursor: Int,
        action: StorySelectionAction,
    ): SelectedStory? {
        val delta = when (action) {
            StorySelectionAction.NEXT -> 1
            StorySelectionAction.PREVIOUS -> -1
            StorySelectionAction.REPEAT -> 0
        }
        val position = cursor + delta
        if (position < 1 || position > lines.size) return null
        return SelectedStory(position = position, text = lines[position - 1])
    }

    fun evaluateLineLength(line: String): StoryLineLengthStatus {
        val count = line.codePointCount(0, line.length)
        return when {
            count < RECOMMENDED_MIN_CHARS -> StoryLineLengthStatus.TOO_SHORT
            count > RECOMMENDED_MAX_CHARS -> StoryLineLengthStatus.OVER_RECOMMENDED
            else -> StoryLineLengthStatus.IDEAL
        }
    }

    fun editDraft(state: StoryAuctionState, draft: String): StoryAuctionState {
        if (state.phase != StoryAuctionPhase.IDLE) return state
        return state.copy(
            draft = draft,
            lines = parseStories(draft),
            cursor = 0,
            lastCopiedText = null,
        )
    }

    fun start(state: StoryAuctionState): StoryAuctionState {
        if (state.lines.isEmpty()) return state
        if (state.phase != StoryAuctionPhase.IDLE && state.phase != StoryAuctionPhase.PAUSED) {
            return state
        }
        return state.copy(phase = StoryAuctionPhase.RUNNING)
    }

    fun pause(state: StoryAuctionState): StoryAuctionState {
        if (state.phase != StoryAuctionPhase.RUNNING) return state
        val nextPhase = if (state.cursor >= state.lines.size) {
            StoryAuctionPhase.DONE
        } else {
            StoryAuctionPhase.PAUSED
        }
        return state.copy(phase = nextPhase)
    }

    fun resetAndClear(): StoryAuctionState = StoryAuctionState()

    /**
     * 推进或回退一次复制操作；调用方先将 [SelectedStory.text] 写入系统剪贴板后再提交状态。
     */
    fun applyCopied(
        state: StoryAuctionState,
        action: StorySelectionAction,
    ): Pair<StoryAuctionState, SelectedStory?> {
        if (state.phase == StoryAuctionPhase.IDLE) return state to null
        if (action == StorySelectionAction.NEXT && state.phase != StoryAuctionPhase.RUNNING) {
            return state to null
        }
        val selected = selectStory(state.lines, state.cursor, action) ?: return state to null
        val done = selected.position == state.lines.size
        val nextPhase = when {
            done -> StoryAuctionPhase.DONE
            state.phase == StoryAuctionPhase.DONE -> StoryAuctionPhase.PAUSED
            else -> state.phase
        }
        val updated = state.copy(
            cursor = selected.position,
            phase = nextPhase,
            lastCopiedText = selected.text,
        )
        return updated to selected
    }
}
