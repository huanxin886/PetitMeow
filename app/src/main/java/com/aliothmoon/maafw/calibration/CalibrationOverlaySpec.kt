package com.aliothmoon.maafw.calibration

import kotlin.math.abs
import kotlin.math.round
import kotlin.math.roundToInt

/**
 * 校准槽位语义图标分类：覆盖目录全部 18 点位 + 33 ROI，并保留 [GENERIC_TARGET] 兜底。
 */
enum class CalibrationIconKind {
    FISHING_CAST,
    FISHING_ROD_SLOT,
    FISHING_BITE,
    FISHING_TENSION,
    FISH_DETECT,
    FISH_BASKET,
    FOOD_EAT,
    STAMINA_ALERT,
    TOOL_WHEEL,
    JOYSTICK,
    CAMERA_ORBIT,
    INTERACT,
    JUMP,
    SPRINT,
    PHONE,
    PHONE_DOCK,
    PHONE_APPS,
    CLOSE,
    CANCEL_DISMISS,
    PLAY_START,
    REWARD,
    DIALOGUE_NEXT,
    DIALOGUE_BUBBLE,
    DIALOGUE_WAIT,
    DIALOGUE_TEXT,
    DIALOG_CHOICE,
    DIALOG_MODAL,
    TOAST_BANNER,
    HUD_CLUSTER,
    GATHER_CATCH,
    ITEM_TAG,
    SKIP_FAST,
    RHYTHM_KEY_A,
    RHYTHM_KEY_W,
    RHYTHM_KEY_D,
    RHYTHM_NOTE,
    NAV_BEACON,
    GENERIC_TARGET,
}

/** 画布参考轮廓形状：圆形功能钮、胶囊/圆角长条钮、ROI 矩形框。 */
enum class CalibrationOverlayShape {
    CIRCLE,
    PILL,
    RECT,
}

/** 单个校准槽位的视觉覆盖元数据（仅用于校准 UI 辅助对齐，不写入 C++ 协议 JSON）。 */
data class SlotVisualSpec(
    val icon: CalibrationIconKind,
    val shape: CalibrationOverlayShape,
    val defaultPreviewDiameter720: Int,
)

/**
 * 槽位视觉元数据映射表与预览尺寸换算工具（纯 JVM 可测）。
 */
object CalibrationVisualCatalog {

    const val PREVIEW_DIAMETER_MIN_PX = 24
    const val PREVIEW_DIAMETER_MAX_PX = 160
    const val PREVIEW_DIAMETER_STEP_PX = 4
    const val DEFAULT_FALLBACK_DIAMETER_PX = 84

    const val ROI_MIN_EDGE_PX = 16
    const val ROI_SIZE_STEP_PX = 8

    private val pointSpecs: Map<String, SlotVisualSpec> = mapOf(
        "cast_button" to SlotVisualSpec(CalibrationIconKind.FISHING_CAST, CalibrationOverlayShape.CIRCLE, 112),
        "eat_button" to SlotVisualSpec(CalibrationIconKind.FOOD_EAT, CalibrationOverlayShape.CIRCLE, 84),
        "dialogue_continue" to SlotVisualSpec(CalibrationIconKind.DIALOGUE_NEXT, CalibrationOverlayShape.PILL, 96),
        "tool_wheel" to SlotVisualSpec(CalibrationIconKind.TOOL_WHEEL, CalibrationOverlayShape.CIRCLE, 88),
        "wheel_rod" to SlotVisualSpec(CalibrationIconKind.FISHING_ROD_SLOT, CalibrationOverlayShape.CIRCLE, 76),
        "overeat_cancel" to SlotVisualSpec(CalibrationIconKind.CANCEL_DISMISS, CalibrationOverlayShape.PILL, 92),
        "joystick_center" to SlotVisualSpec(CalibrationIconKind.JOYSTICK, CalibrationOverlayShape.CIRCLE, 148),
        "camera_drag_center" to SlotVisualSpec(CalibrationIconKind.CAMERA_ORBIT, CalibrationOverlayShape.CIRCLE, 120),
        "interact_button" to SlotVisualSpec(CalibrationIconKind.INTERACT, CalibrationOverlayShape.CIRCLE, 78),
        "jump_button" to SlotVisualSpec(CalibrationIconKind.JUMP, CalibrationOverlayShape.CIRCLE, 88),
        "sprint_button" to SlotVisualSpec(CalibrationIconKind.SPRINT, CalibrationOverlayShape.CIRCLE, 84),
        "phone_button" to SlotVisualSpec(CalibrationIconKind.PHONE, CalibrationOverlayShape.CIRCLE, 56),
        "close_button" to SlotVisualSpec(CalibrationIconKind.CLOSE, CalibrationOverlayShape.CIRCLE, 56),
        "title_start_button" to SlotVisualSpec(CalibrationIconKind.PLAY_START, CalibrationOverlayShape.PILL, 116),
        "reward_dismiss" to SlotVisualSpec(CalibrationIconKind.REWARD, CalibrationOverlayShape.PILL, 96),
        "rhythm_key_a" to SlotVisualSpec(CalibrationIconKind.RHYTHM_KEY_A, CalibrationOverlayShape.CIRCLE, 84),
        "rhythm_key_w" to SlotVisualSpec(CalibrationIconKind.RHYTHM_KEY_W, CalibrationOverlayShape.CIRCLE, 84),
        "rhythm_key_d" to SlotVisualSpec(CalibrationIconKind.RHYTHM_KEY_D, CalibrationOverlayShape.CIRCLE, 84),
    )

    private val roiSpecs: Map<String, SlotVisualSpec> = mapOf(
        "bite_search" to SlotVisualSpec(CalibrationIconKind.FISHING_BITE, CalibrationOverlayShape.RECT, 84),
        "red_line" to SlotVisualSpec(CalibrationIconKind.FISHING_TENSION, CalibrationOverlayShape.RECT, 84),
        "fish_detect" to SlotVisualSpec(CalibrationIconKind.FISH_DETECT, CalibrationOverlayShape.RECT, 84),
        "rod_action" to SlotVisualSpec(CalibrationIconKind.FISHING_CAST, CalibrationOverlayShape.RECT, 84),
        "catch_toast" to SlotVisualSpec(CalibrationIconKind.FISH_BASKET, CalibrationOverlayShape.RECT, 72),
        "hunger_zero" to SlotVisualSpec(CalibrationIconKind.STAMINA_ALERT, CalibrationOverlayShape.RECT, 56),
        "food_slot" to SlotVisualSpec(CalibrationIconKind.FOOD_EAT, CalibrationOverlayShape.RECT, 84),
        "low_stamina_strip" to SlotVisualSpec(CalibrationIconKind.STAMINA_ALERT, CalibrationOverlayShape.RECT, 64),
        "low_stamina_toast" to SlotVisualSpec(CalibrationIconKind.STAMINA_ALERT, CalibrationOverlayShape.RECT, 72),
        "overeat_choice" to SlotVisualSpec(CalibrationIconKind.DIALOG_CHOICE, CalibrationOverlayShape.RECT, 84),
        "center_toast" to SlotVisualSpec(CalibrationIconKind.TOAST_BANNER, CalibrationOverlayShape.RECT, 84),
        "bubble_interior" to SlotVisualSpec(CalibrationIconKind.DIALOGUE_BUBBLE, CalibrationOverlayShape.RECT, 84),
        "bubble_quote" to SlotVisualSpec(CalibrationIconKind.DIALOGUE_BUBBLE, CalibrationOverlayShape.RECT, 64),
        "dialogue_choice" to SlotVisualSpec(CalibrationIconKind.DIALOG_CHOICE, CalibrationOverlayShape.RECT, 84),
        "dialogue_dots" to SlotVisualSpec(CalibrationIconKind.DIALOGUE_WAIT, CalibrationOverlayShape.RECT, 56),
        "dialogue_arrow" to SlotVisualSpec(CalibrationIconKind.DIALOGUE_NEXT, CalibrationOverlayShape.RECT, 56),
        "dialogue_text" to SlotVisualSpec(CalibrationIconKind.DIALOGUE_TEXT, CalibrationOverlayShape.RECT, 84),
        "title_btn" to SlotVisualSpec(CalibrationIconKind.PLAY_START, CalibrationOverlayShape.RECT, 84),
        "top_right_hud" to SlotVisualSpec(CalibrationIconKind.HUD_CLUSTER, CalibrationOverlayShape.RECT, 84),
        "phone_dock" to SlotVisualSpec(CalibrationIconKind.PHONE_DOCK, CalibrationOverlayShape.RECT, 84),
        "phone_apps" to SlotVisualSpec(CalibrationIconKind.PHONE_APPS, CalibrationOverlayShape.RECT, 84),
        "center_dialog" to SlotVisualSpec(CalibrationIconKind.DIALOG_MODAL, CalibrationOverlayShape.RECT, 84),
        "reward_prompt" to SlotVisualSpec(CalibrationIconKind.REWARD, CalibrationOverlayShape.RECT, 84),
        "reward_title" to SlotVisualSpec(CalibrationIconKind.REWARD, CalibrationOverlayShape.RECT, 84),
        "close_x" to SlotVisualSpec(CalibrationIconKind.CLOSE, CalibrationOverlayShape.RECT, 64),
        "catch_search" to SlotVisualSpec(CalibrationIconKind.GATHER_CATCH, CalibrationOverlayShape.RECT, 84),
        "pickup_prompt" to SlotVisualSpec(CalibrationIconKind.INTERACT, CalibrationOverlayShape.RECT, 84),
        "item_tag" to SlotVisualSpec(CalibrationIconKind.ITEM_TAG, CalibrationOverlayShape.RECT, 84),
        "jump_prompt" to SlotVisualSpec(CalibrationIconKind.JUMP, CalibrationOverlayShape.RECT, 84),
        "cook_skip" to SlotVisualSpec(CalibrationIconKind.SKIP_FAST, CalibrationOverlayShape.RECT, 72),
        "rhythm_banner" to SlotVisualSpec(CalibrationIconKind.RHYTHM_NOTE, CalibrationOverlayShape.RECT, 72),
        "rhythm_host" to SlotVisualSpec(CalibrationIconKind.RHYTHM_NOTE, CalibrationOverlayShape.RECT, 84),
        "beacon_search" to SlotVisualSpec(CalibrationIconKind.NAV_BEACON, CalibrationOverlayShape.RECT, 84),
    )

    fun specFor(slot: CalibrationSlot): SlotVisualSpec = specForKey(slot.key, slot.kind)

    fun specForKey(key: String, kind: SlotKind): SlotVisualSpec = when (kind) {
        SlotKind.POINT -> pointSpecs[key] ?: SlotVisualSpec(
            icon = CalibrationIconKind.GENERIC_TARGET,
            shape = CalibrationOverlayShape.CIRCLE,
            defaultPreviewDiameter720 = DEFAULT_FALLBACK_DIAMETER_PX,
        )

        SlotKind.ROI -> roiSpecs[key] ?: SlotVisualSpec(
            icon = CalibrationIconKind.GENERIC_TARGET,
            shape = CalibrationOverlayShape.RECT,
            defaultPreviewDiameter720 = DEFAULT_FALLBACK_DIAMETER_PX,
        )
    }

    /** 将 720p 基准预览直径限制在合法范围 `[24, 160]` 内。 */
    fun clampPreviewDiameter(diameter720: Int): Int =
        diameter720.coerceIn(PREVIEW_DIAMETER_MIN_PX, PREVIEW_DIAMETER_MAX_PX)

    /** 按步进（默认 4px）调整预览直径并做边界裁剪。 */
    fun stepPreviewDiameter(current: Int, deltaSteps: Int): Int =
        clampPreviewDiameter(current + deltaSteps * PREVIEW_DIAMETER_STEP_PX)

    /**
     * 将 720p 基准预览直径换算为当前画布屏幕像素半径：
     * `radius = (clampedDiameter720 / 2) * MatchHeightScale(frame, insets) * canvasScale`
     */
    fun previewRadiusOnCanvasPx(
        diameter720: Int,
        frameWidth: Int,
        frameHeight: Int,
        insets: SafeInsetsPx,
        canvasScale: Float,
    ): Float {
        val clamped = clampPreviewDiameter(diameter720)
        val matchScale = CoordMath.scaleOf(frameWidth, frameHeight, insets)
        return (clamped * 0.5 * matchScale * canvasScale.coerceAtLeast(0.01f).toDouble()).toFloat()
    }
}

/**
 * 内置默认键位与 ROI 基线（严格对齐 `resource/presets/default_anchors.json` 720p 契约），
 * 提供单键重置、全部重置、偏离默认态检测与 ROI 居中缩放工具。
 */
object CalibrationProfileDefaults {

    val builtInPoints: Map<String, PointSpec> = linkedMapOf(
        "cast_button" to PointSpec("bottom_right", -144.0, -174.0),
        "eat_button" to PointSpec("bottom_right", -115.0, -463.0),
        "dialogue_continue" to PointSpec("bottom_center", 0.0, -100.0),
        "tool_wheel" to PointSpec("bottom_right", -115.0, -360.0),
        "wheel_rod" to PointSpec("top_right", -242.0, 63.0),
        "overeat_cancel" to PointSpec("center_right", -482.0, 130.0),
        "joystick_center" to PointSpec("bottom_left", 266.0, -197.0),
        "camera_drag_center" to PointSpec("center_right", -620.0, -70.0),
        "interact_button" to PointSpec("center_right", -482.0, 60.0),
        "jump_button" to PointSpec("bottom_right", -288.0, -309.0),
        "sprint_button" to PointSpec("bottom_right", -318.0, -133.0),
        "phone_button" to PointSpec("top_left", 62.0, 34.0),
        "close_button" to PointSpec("top_right", -68.0, 46.0),
        "title_start_button" to PointSpec("bottom_center", 0.0, -130.0),
        "reward_dismiss" to PointSpec("bottom_center", 0.0, -45.0),
        "rhythm_key_a" to PointSpec("bottom_center", -180.0, -110.0),
        "rhythm_key_w" to PointSpec("bottom_center", 0.0, -110.0),
        "rhythm_key_d" to PointSpec("bottom_center", 180.0, -110.0),
    )

    val builtInRois: Map<String, RoiSpec> = linkedMapOf(
        "bite_search" to RoiSpec("center", -560.0, -320.0, 1120.0, 620.0),
        "red_line" to RoiSpec("center", -560.0, -260.0, 1120.0, 480.0),
        "fish_detect" to RoiSpec("center", -608.0, -268.0, 1216.0, 493.0),
        "rod_action" to RoiSpec("bottom_right", -172.0, -416.0, 114.0, 112.0),
        "hunger_zero" to RoiSpec("bottom_right", -202.0, -486.0, 46.0, 46.0),
        "food_slot" to RoiSpec("bottom_right", -162.0, -510.0, 94.0, 94.0),
        "low_stamina_strip" to RoiSpec("top_center", -55.0, 192.0, 110.0, 38.0),
        "low_stamina_toast" to RoiSpec("top_center", -270.0, 180.0, 540.0, 62.0),
        "center_toast" to RoiSpec("top_center", -380.0, 110.0, 760.0, 250.0),
        "bubble_interior" to RoiSpec("bottom_center", -280.0, -185.0, 560.0, 145.0),
        "bubble_quote" to RoiSpec("bottom_center", 286.0, -240.0, 68.0, 50.0),
        "dialogue_choice" to RoiSpec("center_right", -630.0, -280.0, 560.0, 500.0),
        "dialogue_dots" to RoiSpec("bottom_center", -35.0, -58.0, 70.0, 33.0),
        "dialogue_arrow" to RoiSpec("bottom_center", -25.0, -38.0, 50.0, 36.0),
        "dialogue_text" to RoiSpec("bottom_center", -315.0, -200.0, 625.0, 145.0),
        "catch_toast" to RoiSpec("center_left", 55.0, 20.0, 220.0, 68.0),
        "overeat_choice" to RoiSpec("center_right", -630.0, -100.0, 560.0, 280.0),
        "title_btn" to RoiSpec("bottom_center", -160.0, -175.0, 320.0, 95.0),
        "top_right_hud" to RoiSpec("top_right", -420.0, 0.0, 420.0, 120.0),
        "phone_dock" to RoiSpec("bottom_left", 100.0, -155.0, 470.0, 140.0),
        "phone_apps" to RoiSpec("top_left", 90.0, 140.0, 505.0, 450.0),
        "center_dialog" to RoiSpec("center", -320.0, -180.0, 640.0, 380.0),
        "reward_prompt" to RoiSpec("bottom_center", -220.0, -160.0, 440.0, 150.0),
        "reward_title" to RoiSpec("top_center", -160.0, 110.0, 320.0, 95.0),
        "close_x" to RoiSpec("top_right", -130.0, 0.0, 130.0, 100.0),
        "catch_search" to RoiSpec("center", -400.0, -260.0, 800.0, 460.0),
        "pickup_prompt" to RoiSpec("center_right", -630.0, -120.0, 500.0, 320.0),
        "item_tag" to RoiSpec("center", -320.0, -210.0, 640.0, 410.0),
        "jump_prompt" to RoiSpec("bottom_right", -356.0, -377.0, 136.0, 136.0),
        "cook_skip" to RoiSpec("top_right", -200.0, 10.0, 180.0, 80.0),
        "rhythm_banner" to RoiSpec("top_center", -140.0, 176.0, 280.0, 58.0),
        "rhythm_host" to RoiSpec("center", -70.0, -30.0, 140.0, 180.0),
        "beacon_search" to RoiSpec("center", -620.0, -320.0, 1240.0, 610.0),
    )

    fun builtInDefaultProfile(name: String = "default_1280x720"): CalibrationProfile =
        CalibrationProfile(
            schemaVersion = 1,
            name = name,
            refWidth = 1280,
            refHeight = CoordMath.REF_HEIGHT,
            scalingMode = "MatchHeight",
            points = builtInPoints,
            rois = builtInRois,
        )

    /**
     * 若外部预设 Profile 使用非 720.0 基准高度（如 1080.0），归一化到 `CoordMath.REF_HEIGHT`（720.0）
     * 并用内置默认表补全缺失键位，确保 51 项均有稳定默认值。
     */
    fun normalizeAndFillDefaults(raw: CalibrationProfile): CalibrationProfile {
        val factor = if (raw.refHeight > 0.0 && abs(raw.refHeight - CoordMath.REF_HEIGHT) > 0.01) {
            CoordMath.REF_HEIGHT / raw.refHeight
        } else {
            1.0
        }
        val normalizedPoints = raw.points.mapValues { (_, sp) ->
            if (factor == 1.0) sp else sp.copy(dx = round2(sp.dx * factor), dy = round2(sp.dy * factor))
        }
        val normalizedRois = raw.rois.mapValues { (_, sp) ->
            if (factor == 1.0) {
                sp
            } else {
                sp.copy(
                    x = round2(sp.x * factor),
                    y = round2(sp.y * factor),
                    w = round2(sp.w * factor),
                    h = round2(sp.h * factor),
                )
            }
        }
        return raw.copy(
            schemaVersion = 1,
            refWidth = 1280,
            refHeight = CoordMath.REF_HEIGHT,
            scalingMode = "MatchHeight",
            points = builtInPoints + normalizedPoints,
            rois = builtInRois + normalizedRois,
        )
    }

    fun effectivePointSpec(
        profile: CalibrationProfile,
        defaults: CalibrationProfile,
        slotKey: String,
    ): PointSpec? = profile.points[slotKey] ?: defaults.points[slotKey] ?: builtInPoints[slotKey]

    fun effectiveRoiSpec(
        profile: CalibrationProfile,
        defaults: CalibrationProfile,
        slotKey: String,
    ): RoiSpec? = profile.rois[slotKey] ?: defaults.rois[slotKey] ?: builtInRois[slotKey]

    /** 判断单个槽位是否偏离默认值（比较锚点边与坐标/宽高，容忍 0.01 浮点舍入误差）。 */
    fun isSlotModified(
        profile: CalibrationProfile,
        defaults: CalibrationProfile,
        slot: CalibrationSlot,
        tolerance: Double = 0.01,
    ): Boolean = when (slot.kind) {
        SlotKind.POINT -> {
            val cur = profile.points[slot.key] ?: return false
            val def = defaults.points[slot.key] ?: builtInPoints[slot.key] ?: return true
            Anchor.fromWire(cur.anchor) != Anchor.fromWire(def.anchor) ||
                abs(cur.dx - def.dx) > tolerance ||
                abs(cur.dy - def.dy) > tolerance
        }

        SlotKind.ROI -> {
            val cur = profile.rois[slot.key] ?: return false
            val def = defaults.rois[slot.key] ?: builtInRois[slot.key] ?: return true
            Anchor.fromWire(cur.anchor) != Anchor.fromWire(def.anchor) ||
                abs(cur.x - def.x) > tolerance ||
                abs(cur.y - def.y) > tolerance ||
                abs(cur.w - def.w) > tolerance ||
                abs(cur.h - def.h) > tolerance
        }
    }

    /** 统计目录中偏离默认值的槽位总数。 */
    fun modifiedSlotCount(
        profile: CalibrationProfile,
        defaults: CalibrationProfile,
    ): Int = CalibrationCatalog.allSlots.count { isSlotModified(profile, defaults, it) }

    /** 将单个槽位重置为默认锚点与默认坐标/区域，不改动其他槽位。 */
    fun resetSlot(
        profile: CalibrationProfile,
        defaults: CalibrationProfile,
        slot: CalibrationSlot,
    ): CalibrationProfile = when (slot.kind) {
        SlotKind.POINT -> {
            val def = defaults.points[slot.key] ?: builtInPoints[slot.key]
            val updated = if (def != null) {
                profile.points + (slot.key to def)
            } else {
                profile.points - slot.key
            }
            profile.copy(points = updated)
        }

        SlotKind.ROI -> {
            val def = defaults.rois[slot.key] ?: builtInRois[slot.key]
            val updated = if (def != null) {
                profile.rois + (slot.key to def)
            } else {
                profile.rois - slot.key
            }
            profile.copy(rois = updated)
        }
    }

    /** 将全部槽位重置为内置/预设默认位置，保留现有 Profile 名称与 schema v1 契约。 */
    fun resetAll(
        profile: CalibrationProfile,
        defaults: CalibrationProfile,
    ): CalibrationProfile = profile.copy(
        schemaVersion = 1,
        refWidth = 1280,
        refHeight = CoordMath.REF_HEIGHT,
        scalingMode = "MatchHeight",
        points = builtInPoints + defaults.points,
        rois = builtInRois + defaults.rois,
    )

    /**
     * 围绕当前中心点调整 ROI 像素宽高，自动裁剪在画面 `[0, frameWidth] × [0, frameHeight]` 范围内。
     */
    fun resizeRoiAroundCenter(
        current: PixelRect,
        newWidth: Int,
        newHeight: Int,
        frameWidth: Int,
        frameHeight: Int,
        minEdge: Int = CalibrationVisualCatalog.ROI_MIN_EDGE_PX,
    ): PixelRect {
        val safeFrameW = frameWidth.coerceAtLeast(1)
        val safeFrameH = frameHeight.coerceAtLeast(1)
        val safeMinW = minEdge.coerceIn(1, safeFrameW)
        val safeMinH = minEdge.coerceIn(1, safeFrameH)
        val targetW = newWidth.coerceIn(safeMinW, safeFrameW)
        val targetH = newHeight.coerceIn(safeMinH, safeFrameH)
        val centerX = current.x + current.w * 0.5
        val centerY = current.y + current.h * 0.5
        val nx = (centerX - targetW * 0.5).roundToInt().coerceIn(0, safeFrameW - targetW)
        val ny = (centerY - targetH * 0.5).roundToInt().coerceIn(0, safeFrameH - targetH)
        return PixelRect(x = nx, y = ny, w = targetW, h = targetH)
    }

    private fun round2(v: Double): Double = round(v * 100.0) / 100.0
}
