package com.aliothmoon.maafw.ui.calibration

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.ContentCut
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.calibration.Anchor
import com.aliothmoon.maafw.calibration.CalibrationSlot
import com.aliothmoon.maafw.calibration.CalibrationVisualCatalog
import com.aliothmoon.maafw.calibration.PixelRect
import com.aliothmoon.maafw.calibration.SlotKind
import com.aliothmoon.maafw.calibration.SlotVisualSpec
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import kotlin.math.abs
import kotlin.math.roundToInt

private val AnchorGridRows: List<List<Anchor>> = listOf(
    listOf(Anchor.TOP_LEFT, Anchor.TOP_CENTER, Anchor.TOP_RIGHT),
    listOf(Anchor.CENTER_LEFT, Anchor.CENTER, Anchor.CENTER_RIGHT),
    listOf(Anchor.BOTTOM_LEFT, Anchor.BOTTOM_CENTER, Anchor.BOTTOM_RIGHT),
)

@StringRes
private fun Anchor.shortLabelRes(): Int = when (this) {
    Anchor.TOP_LEFT -> R.string.cal_anchor_tl
    Anchor.TOP_CENTER -> R.string.cal_anchor_tc
    Anchor.TOP_RIGHT -> R.string.cal_anchor_tr
    Anchor.CENTER_LEFT -> R.string.cal_anchor_cl
    Anchor.CENTER -> R.string.cal_anchor_c
    Anchor.CENTER_RIGHT -> R.string.cal_anchor_cr
    Anchor.BOTTOM_LEFT -> R.string.cal_anchor_bl
    Anchor.BOTTOM_CENTER -> R.string.cal_anchor_bc
    Anchor.BOTTOM_RIGHT -> R.string.cal_anchor_br
}

@Composable
internal fun PointPreviewSizeSection(
    previewDiameter720: Int,
    defaultDiameter720: Int,
    onChange: (Int) -> Unit,
    onResetSize: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val isCustom = previewDiameter720 != defaultDiameter720

    Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(R.string.cal_preview_size_label),
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.Medium,
            )
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Text(
                    text = stringResource(R.string.cal_preview_size_value, previewDiameter720),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.primary,
                    fontWeight = FontWeight.SemiBold,
                )
                if (isCustom) {
                    TextButton(
                        onClick = onResetSize,
                        contentPadding = PaddingValues(horizontal = 6.dp, vertical = 0.dp),
                        modifier = Modifier.height(24.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.cal_reset_size),
                            style = MaterialTheme.typography.labelSmall,
                        )
                    }
                }
            }
        }

        StepperSliderRow(
            value = previewDiameter720,
            min = CalibrationVisualCatalog.PREVIEW_DIAMETER_MIN_PX,
            max = CalibrationVisualCatalog.PREVIEW_DIAMETER_MAX_PX,
            step = CalibrationVisualCatalog.PREVIEW_DIAMETER_STEP_PX,
            onValueChange = { onChange(CalibrationVisualCatalog.clampPreviewDiameter(it)) },
        )
    }
}

@Composable
internal fun RoiRangeSizeSection(
    currentRoi: PixelRect,
    defaultRoi: PixelRect?,
    frameW: Int,
    frameH: Int,
    hasFrame: Boolean,
    onResize: (Int, Int) -> Unit,
    onResetSize: () -> Unit,
    onCropTemplate: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val minW = CalibrationVisualCatalog.ROI_MIN_EDGE_PX.coerceAtMost(frameW.coerceAtLeast(1))
    val minH = CalibrationVisualCatalog.ROI_MIN_EDGE_PX.coerceAtMost(frameH.coerceAtLeast(1))
    val sizeModified = defaultRoi != null &&
        (abs(currentRoi.w - defaultRoi.w) > 1 || abs(currentRoi.h - defaultRoi.h) > 1)

    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(R.string.cal_roi_size_label),
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.Medium,
            )
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(4.dp),
            ) {
                Text(
                    text = "${currentRoi.w}×${currentRoi.h} px",
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.primary,
                    fontWeight = FontWeight.SemiBold,
                )
                if (sizeModified) {
                    TextButton(
                        onClick = onResetSize,
                        contentPadding = PaddingValues(horizontal = 6.dp, vertical = 0.dp),
                        modifier = Modifier.height(24.dp),
                    ) {
                        Text(
                            text = stringResource(R.string.cal_reset_size),
                            style = MaterialTheme.typography.labelSmall,
                        )
                    }
                }
            }
        }

        StepperSliderRow(
            prefixLabel = stringResource(R.string.cal_roi_width_short),
            value = currentRoi.w.coerceIn(minW, frameW.coerceAtLeast(minW)),
            min = minW,
            max = frameW.coerceAtLeast(minW),
            step = CalibrationVisualCatalog.ROI_SIZE_STEP_PX,
            onValueChange = { newW -> onResize(newW, currentRoi.h) },
        )

        StepperSliderRow(
            prefixLabel = stringResource(R.string.cal_roi_height_short),
            value = currentRoi.h.coerceIn(minH, frameH.coerceAtLeast(minH)),
            min = minH,
            max = frameH.coerceAtLeast(minH),
            step = CalibrationVisualCatalog.ROI_SIZE_STEP_PX,
            onValueChange = { newH -> onResize(currentRoi.w, newH) },
        )

        if (hasFrame) {
            MaaOutlinedButton(
                onClick = onCropTemplate,
                modifier = Modifier
                    .fillMaxWidth()
                    .height(34.dp),
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 0.dp),
            ) {
                Icon(Icons.Outlined.ContentCut, contentDescription = null, modifier = Modifier.size(15.dp))
                Spacer(Modifier.width(6.dp))
                Text(
                    text = stringResource(R.string.cal_crop_template),
                    style = MaterialTheme.typography.labelSmall,
                    maxLines = 1,
                )
            }
        }
    }
}

@Composable
internal fun StepperSliderRow(
    value: Int,
    min: Int,
    max: Int,
    step: Int,
    onValueChange: (Int) -> Unit,
    prefixLabel: String? = null,
) {
    val scheme = MaterialTheme.colorScheme
    val safeMax = max.coerceAtLeast(min)
    val clamped = value.coerceIn(min, safeMax)

    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(4.dp),
    ) {
        if (prefixLabel != null) {
            Text(
                text = prefixLabel,
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.width(18.dp),
            )
        }
        Surface(
            shape = CircleShape,
            color = scheme.surfaceVariant.copy(alpha = if (clamped > min) 0.85f else 0.35f),
            modifier = Modifier
                .size(28.dp)
                .clip(CircleShape)
                .clickable(enabled = clamped > min) {
                    onValueChange((clamped - step).coerceIn(min, safeMax))
                },
        ) {
            Box(contentAlignment = Alignment.Center) {
                Icon(
                    imageVector = Icons.Outlined.Remove,
                    contentDescription = stringResource(R.string.cal_size_decrease),
                    tint = if (clamped > min) scheme.onSurfaceVariant else scheme.onSurfaceVariant.copy(alpha = 0.4f),
                    modifier = Modifier.size(16.dp),
                )
            }
        }

        Slider(
            value = clamped.toFloat(),
            onValueChange = { onValueChange(it.roundToInt().coerceIn(min, safeMax)) },
            valueRange = min.toFloat()..safeMax.toFloat(),
            enabled = safeMax > min,
            modifier = Modifier
                .weight(1f)
                .height(30.dp),
        )

        Surface(
            shape = CircleShape,
            color = scheme.surfaceVariant.copy(alpha = if (clamped < safeMax) 0.85f else 0.35f),
            modifier = Modifier
                .size(28.dp)
                .clip(CircleShape)
                .clickable(enabled = clamped < safeMax) {
                    onValueChange((clamped + step).coerceIn(min, safeMax))
                },
        ) {
            Box(contentAlignment = Alignment.Center) {
                Icon(
                    imageVector = Icons.Outlined.Add,
                    contentDescription = stringResource(R.string.cal_size_increase),
                    tint = if (clamped < safeMax) scheme.onSurfaceVariant else scheme.onSurfaceVariant.copy(alpha = 0.4f),
                    modifier = Modifier.size(16.dp),
                )
            }
        }
    }
}

@Composable
internal fun AnchorGridSection(
    currentAnchor: Anchor,
    onSelectAnchor: (Anchor) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Column(verticalArrangement = Arrangement.spacedBy(5.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Text(
                text = stringResource(R.string.cal_anchor_section_title),
                style = MaterialTheme.typography.labelMedium,
                fontWeight = FontWeight.Medium,
            )
            Text(
                text = currentAnchor.wire,
                style = MaterialTheme.typography.labelSmall,
                color = scheme.primary,
                fontWeight = FontWeight.Medium,
            )
        }

        Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
            AnchorGridRows.forEach { rowAnchors ->
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(4.dp),
                ) {
                    rowAnchors.forEach { anchor ->
                        val selected = anchor == currentAnchor
                        Surface(
                            shape = RoundedCornerShape(7.dp),
                            color = if (selected) scheme.primaryContainer else scheme.surfaceVariant.copy(alpha = 0.48f),
                            border = BorderStroke(
                                width = if (selected) 1.5.dp else 1.dp,
                                color = if (selected) scheme.primary else scheme.outlineVariant.copy(alpha = 0.45f),
                            ),
                            modifier = Modifier
                                .weight(1f)
                                .height(29.dp)
                                .clip(RoundedCornerShape(7.dp))
                                .clickable { onSelectAnchor(anchor) },
                        ) {
                            Box(contentAlignment = Alignment.Center) {
                                Text(
                                    text = stringResource(anchor.shortLabelRes()),
                                    style = MaterialTheme.typography.labelSmall,
                                    fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
                                    color = if (selected) scheme.onPrimaryContainer else scheme.onSurface,
                                    maxLines = 1,
                                    softWrap = false,
                                )
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
internal fun CompactWrapChip(
    label: String,
    selected: Boolean,
    onClick: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        shape = RoundedCornerShape(8.dp),
        color = if (selected) scheme.primaryContainer else scheme.surfaceVariant.copy(alpha = 0.45f),
        border = BorderStroke(
            width = if (selected) 1.25.dp else 1.dp,
            color = if (selected) scheme.primary else scheme.outlineVariant.copy(alpha = 0.45f),
        ),
        modifier = Modifier
            .clip(RoundedCornerShape(8.dp))
            .clickable(onClick = onClick),
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Normal,
            color = if (selected) scheme.onPrimaryContainer else scheme.onSurface,
            maxLines = 1,
            modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
        )
    }
}

@Composable
internal fun SlotListRow(
    slot: CalibrationSlot,
    visualSpec: SlotVisualSpec,
    isSelected: Boolean,
    isModified: Boolean,
    onClick: () -> Unit,
    onJumpToControls: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val isPoint = slot.kind == SlotKind.POINT
    val iconBg = when {
        isSelected -> scheme.primary.copy(alpha = 0.18f)
        isPoint -> scheme.primaryContainer.copy(alpha = 0.65f)
        else -> scheme.tertiaryContainer.copy(alpha = 0.65f)
    }
    val iconFg = if (isPoint) scheme.primary else scheme.tertiary

    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(9.dp))
            .background(
                if (isSelected) scheme.primaryContainer.copy(alpha = 0.72f)
                else scheme.surfaceVariant.copy(alpha = 0.36f),
            )
            .border(
                width = if (isSelected) 1.5.dp else 0.dp,
                color = if (isSelected) scheme.primary else Color.Transparent,
                shape = RoundedCornerShape(9.dp),
            )
            .clickable(onClick = onClick)
            .padding(horizontal = 8.dp, vertical = 6.dp),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Box(
            modifier = Modifier
                .size(28.dp)
                .clip(RoundedCornerShape(7.dp))
                .background(iconBg),
            contentAlignment = Alignment.Center,
        ) {
            CalibrationGlyphIcon(
                icon = visualSpec.icon,
                tint = iconFg,
                modifier = Modifier.size(18.dp),
            )
        }

        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = stringResource(slot.labelRes),
                style = MaterialTheme.typography.bodySmall,
                fontWeight = if (isSelected) FontWeight.SemiBold else FontWeight.Normal,
                color = if (isSelected) scheme.onPrimaryContainer else scheme.onSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = "${if (isPoint) "PT" else "ROI"} · ${stringResource(slot.module.labelRes)} · ${slot.key}",
                style = MaterialTheme.typography.labelSmall,
                color = if (isSelected) scheme.onPrimaryContainer.copy(alpha = 0.8f) else scheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }

        SlotStatusBadge(isModified = isModified)

        if (isSelected) {
            IconButton(
                onClick = onJumpToControls,
                modifier = Modifier.size(26.dp),
            ) {
                Icon(
                    imageVector = Icons.Outlined.Tune,
                    contentDescription = stringResource(R.string.cal_jump_to_controls),
                    tint = scheme.primary,
                    modifier = Modifier.size(16.dp),
                )
            }
        }
    }
}

@Composable
internal fun SlotStatusBadge(isModified: Boolean) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        shape = RoundedCornerShape(6.dp),
        color = if (isModified) scheme.tertiaryContainer else scheme.surfaceVariant.copy(alpha = 0.6f),
    ) {
        Text(
            text = stringResource(if (isModified) R.string.cal_badge_modified else R.string.cal_badge_default),
            style = MaterialTheme.typography.labelSmall,
            fontWeight = if (isModified) FontWeight.SemiBold else FontWeight.Normal,
            color = if (isModified) scheme.onTertiaryContainer else scheme.onSurfaceVariant,
            modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
        )
    }
}
