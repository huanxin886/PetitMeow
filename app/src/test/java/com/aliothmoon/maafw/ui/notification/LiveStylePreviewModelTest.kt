package com.aliothmoon.maafw.ui.notification

import com.aliothmoon.maafw.notification.RunProgressSnapshots
import com.aliothmoon.maafw.notification.live.LiveChipContent
import com.aliothmoon.maafw.notification.live.LiveStyle
import com.aliothmoon.maafw.notification.live.LiveTrackerIcon
import com.aliothmoon.maafw.notification.live.RunNotificationContent
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class LiveStylePreviewModelTest {

    private fun sampleContent() = RunNotificationContent(
        title = "海滩自动钓鱼",
        text = "抛竿收线中",
        progressLabel = "3/5",
        taskLabel = "海滩自动钓鱼",
        statusLine = "抛竿收线中",
        progress = (RunProgressSnapshots.PROGRESS_MAX * 0.68f).toInt(),
        indeterminate = false,
        barColor = RunProgressSnapshots.BAR_COLOR,
    )

    @Test
    fun `island preview maps all chip content choices without leaking AOD or task fallback`() {
        val frame = sampleContent()
        val hidden = "胶囊文本已隐藏"

        val both = resolveIslandPreviewModel(LiveStyle(chipContent = LiveChipContent.BOTH), frame, "PetitMeow", hidden)
        assertEquals("海滩自动钓鱼", both.title)
        assertEquals("3/5", both.subtitle)
        assertFalse(both.mutedTitle)

        // PROGRESS 档位的大岛副标题留空，不得把 AOD 百分比 "68%" 混入副标题
        val progress = resolveIslandPreviewModel(LiveStyle(chipContent = LiveChipContent.PROGRESS), frame, "PetitMeow", hidden)
        assertEquals("3/5", progress.title)
        assertEquals("", progress.subtitle)
        assertFalse(progress.mutedTitle)

        // TASK 档位的大岛副标题留空，不得把任务名重复显示两行
        val task = resolveIslandPreviewModel(LiveStyle(chipContent = LiveChipContent.TASK), frame, "PetitMeow", hidden)
        assertEquals("海滩自动钓鱼", task.title)
        assertEquals("", task.subtitle)
        assertFalse(task.mutedTitle)

        val log = resolveIslandPreviewModel(LiveStyle(chipContent = LiveChipContent.LOG), frame, "PetitMeow", hidden)
        assertEquals("海滩自动钓鱼", log.title)
        assertEquals("抛竿收线中", log.subtitle)
        assertFalse(log.mutedTitle)

        // NONE 档位显式展示隐藏占位文案并弱化标题色，而非回填任务名
        val none = resolveIslandPreviewModel(LiveStyle(chipContent = LiveChipContent.NONE), frame, "PetitMeow", hidden)
        assertEquals(hidden, none.title)
        assertEquals("", none.subtitle)
        assertTrue(none.mutedTitle)
    }

    @Test
    fun `island preview maps default tracker icon to app icon`() {
        val frame = sampleContent()

        val defaultModel = resolveIslandPreviewModel(LiveStyle(trackerIcon = LiveTrackerIcon.DEFAULT), frame, "PetitMeow", "hidden")
        assertEquals(LiveTrackerIcon.APP, defaultModel.trackerIcon)

        val appModel = resolveIslandPreviewModel(LiveStyle(trackerIcon = LiveTrackerIcon.APP), frame, "PetitMeow", "hidden")
        assertEquals(LiveTrackerIcon.APP, appModel.trackerIcon)

        val customModel = resolveIslandPreviewModel(LiveStyle(trackerIcon = LiveTrackerIcon.CUSTOM), frame, "PetitMeow", "hidden")
        assertEquals(LiveTrackerIcon.CUSTOM, customModel.trackerIcon)
    }
}
