package com.aliothmoon.maafw.ui.calibration

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.AutoFixHigh
import androidx.compose.material.icons.outlined.BurstMode
import androidx.compose.material.icons.outlined.CameraAlt
import androidx.compose.material.icons.outlined.FileDownload
import androidx.compose.material.icons.outlined.FileUpload
import androidx.compose.material.icons.outlined.PhotoLibrary
import androidx.compose.material.icons.outlined.RestartAlt
import androidx.compose.material.icons.outlined.Restore
import androidx.compose.material.icons.outlined.Save
import androidx.compose.material.icons.outlined.Timer
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.calibration.Anchor
import com.aliothmoon.maafw.calibration.CalibrationCatalog
import com.aliothmoon.maafw.calibration.CalibrationProfile
import com.aliothmoon.maafw.calibration.CalibrationProfileDefaults
import com.aliothmoon.maafw.calibration.CalibrationSlot
import com.aliothmoon.maafw.calibration.CalibrationVisualCatalog
import com.aliothmoon.maafw.calibration.CaptureMode
import com.aliothmoon.maafw.calibration.PixelRect
import com.aliothmoon.maafw.calibration.SafeInsetsPx
import com.aliothmoon.maafw.calibration.SlotKind
import com.aliothmoon.maafw.calibration.SlotModule
import com.aliothmoon.maafw.calibration.SlotVisualSpec
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import kotlinx.coroutines.launch

/**
 * 校准控制面板（横屏居右、竖屏居底）：
 * - 主体采用单一纵向 [LazyColumn]，消除窄横滚条并彻底避免横屏矮屏下键位列表被挤压不可见
 * - 锚点采用 3x3 空间九宫格，分类筛选采用多行自动换行 [FlowRow]
 * - 底部固定简洁操作栏（重置当前 / 重置全部 / 保存）始终可见
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun CalibrationControlPanel(
    profile: CalibrationProfile,
    defaultProfile: CalibrationProfile,
    selectedSlot: CalibrationSlot,
    selectedVisualSpec: SlotVisualSpec,
    currentAnchor: Anchor,
    previewDiameter720: Int,
    hasCustomPreviewSizeForSelected: Boolean,
    hasAnyCustomPreviewSize: Boolean,
    currentPixelRoi: PixelRect?,
    defaultPixelRoi: PixelRect?,
    frameW: Int,
    frameH: Int,
    hasFrame: Boolean,
    moduleFilter: SlotModule?,
    useSafeInsets: Boolean,
    effectiveInsets: SafeInsetsPx,
    busyCapturing: Boolean,
    busyAutoCal: Boolean,
    onCapture: (CaptureMode) -> Unit,
    onPickImage: () -> Unit,
    onExportZip: () -> Unit,
    onImportZip: () -> Unit,
    onAutoCal: () -> Unit,
    onToggleSafeInsets: (Boolean) -> Unit,
    onSelectAnchor: (Anchor) -> Unit,
    onPreviewDiameterChange: (Int) -> Unit,
    onResetPreviewDiameter: () -> Unit,
    onResizeRoi: (Int, Int) -> Unit,
    onResetRoiSize: () -> Unit,
    onCropTemplate: () -> Unit,
    onSelectModuleFilter: (SlotModule?) -> Unit,
    onSelectSlot: (CalibrationSlot) -> Unit,
    onResetCurrentSlot: () -> Unit,
    onRequestResetAll: () -> Unit,
    onSave: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val scheme = MaterialTheme.colorScheme
    val listState = rememberLazyListState()
    val scope = rememberCoroutineScope()

    val moduleCounts = remember {
        CalibrationCatalog.allSlots.groupingBy { it.module }.eachCount()
    }
    val filteredSlots = remember(moduleFilter) {
        CalibrationCatalog.allSlots.filter { moduleFilter == null || it.module == moduleFilter }
    }
    val modifiedMap = remember(profile, defaultProfile) {
        CalibrationCatalog.allSlots.associate { slot ->
            slot.key to CalibrationProfileDefaults.isSlotModified(profile, defaultProfile, slot)
        }
    }
    val modifiedCount = remember(modifiedMap) { modifiedMap.values.count { it } }
    val isCurrentSlotModified = modifiedMap[selectedSlot.key] == true
    val canResetCurrentSlot = isCurrentSlotModified || hasCustomPreviewSizeForSelected
    val canResetAll = modifiedCount > 0 || hasAnyCustomPreviewSize

    Surface(
        modifier = modifier,
        color = scheme.surface,
        tonalElevation = 2.dp,
    ) {
        Column(modifier = Modifier.fillMaxSize()) {
            // 单一纵向滚动体：工具栏 -> 当前键位调节 -> 分类筛选 FlowRow -> 51 个键位列表
            LazyColumn(
                state = listState,
                modifier = Modifier
                    .weight(1f)
                    .fillMaxWidth(),
                contentPadding = PaddingValues(horizontal = 10.dp, vertical = 8.dp),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                item(key = "section_tools") {
                    PanelSectionCard {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            CompactToolIcon(
                                icon = Icons.Outlined.CameraAlt,
                                contentDescription = stringResource(R.string.cal_capture_now),
                                enabled = !busyCapturing,
                                onClick = { onCapture(CaptureMode.IMMEDIATE) },
                            )
                            CompactToolIcon(
                                icon = Icons.Outlined.Timer,
                                contentDescription = stringResource(R.string.cal_capture_3s),
                                enabled = !busyCapturing,
                                onClick = { onCapture(CaptureMode.COUNTDOWN_3S) },
                            )
                            CompactToolIcon(
                                icon = Icons.Outlined.BurstMode,
                                contentDescription = stringResource(R.string.cal_capture_burst),
                                enabled = !busyCapturing,
                                onClick = { onCapture(CaptureMode.BURST_5) },
                            )
                            CompactToolIcon(
                                icon = Icons.Outlined.PhotoLibrary,
                                contentDescription = stringResource(R.string.cal_pick_image),
                                enabled = true,
                                onClick = onPickImage,
                            )
                            CompactToolIcon(
                                icon = Icons.Outlined.FileUpload,
                                contentDescription = stringResource(R.string.cal_export_zip),
                                enabled = true,
                                onClick = onExportZip,
                            )
                            CompactToolIcon(
                                icon = Icons.Outlined.FileDownload,
                                contentDescription = stringResource(R.string.cal_import_zip),
                                enabled = true,
                                onClick = onImportZip,
                            )
                        }

                        MaaOutlinedButton(
                            onClick = onAutoCal,
                            enabled = hasFrame && !busyCapturing && !busyAutoCal,
                            modifier = Modifier
                                .fillMaxWidth()
                                .height(34.dp),
                            contentPadding = PaddingValues(horizontal = 10.dp, vertical = 0.dp),
                        ) {
                            Icon(Icons.Outlined.AutoFixHigh, contentDescription = null, modifier = Modifier.size(15.dp))
                            Spacer(Modifier.width(6.dp))
                            Text(
                                text = stringResource(
                                    if (busyAutoCal) R.string.cal_auto_running else R.string.cal_auto_button,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }

                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Text(
                                text = stringResource(
                                    R.string.cal_safe_insets_toggle,
                                    effectiveInsets.left,
                                    effectiveInsets.top,
                                    effectiveInsets.right,
                                    effectiveInsets.bottom,
                                ),
                                style = MaterialTheme.typography.labelSmall,
                                color = scheme.onSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                                modifier = Modifier.weight(1f),
                            )
                            Spacer(Modifier.width(6.dp))
                            Switch(
                                checked = useSafeInsets,
                                onCheckedChange = onToggleSafeInsets,
                            )
                        }
                    }
                }

                item(key = "section_current_slot") {
                    PanelSectionCard {
                        CurrentSlotHeader(
                            slot = selectedSlot,
                            visualSpec = selectedVisualSpec,
                            isModified = isCurrentSlotModified,
                        )

                        HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.45f))

                        when (selectedSlot.kind) {
                            SlotKind.POINT -> {
                                PointPreviewSizeSection(
                                    previewDiameter720 = previewDiameter720,
                                    defaultDiameter720 = selectedVisualSpec.defaultPreviewDiameter720,
                                    onChange = onPreviewDiameterChange,
                                    onResetSize = onResetPreviewDiameter,
                                )
                            }

                            SlotKind.ROI -> {
                                if (currentPixelRoi != null) {
                                    RoiRangeSizeSection(
                                        currentRoi = currentPixelRoi,
                                        defaultRoi = defaultPixelRoi,
                                        frameW = frameW,
                                        frameH = frameH,
                                        hasFrame = hasFrame,
                                        onResize = onResizeRoi,
                                        onResetSize = onResetRoiSize,
                                        onCropTemplate = onCropTemplate,
                                    )
                                }
                            }
                        }

                        HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.45f))

                        AnchorGridSection(
                            currentAnchor = currentAnchor,
                            onSelectAnchor = onSelectAnchor,
                        )
                    }
                }

                item(key = "section_categories") {
                    PanelSectionCard {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween,
                        ) {
                            Text(
                                text = stringResource(R.string.cal_slot_list_title),
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = FontWeight.SemiBold,
                                color = scheme.onSurface,
                            )
                            Text(
                                text = if (modifiedCount > 0) {
                                    stringResource(
                                        R.string.cal_modified_summary,
                                        modifiedCount,
                                        CalibrationCatalog.allSlots.size,
                                    )
                                } else {
                                    stringResource(R.string.cal_all_default_summary, CalibrationCatalog.allSlots.size)
                                },
                                style = MaterialTheme.typography.labelSmall,
                                color = if (modifiedCount > 0) scheme.primary else scheme.onSurfaceVariant,
                                fontWeight = if (modifiedCount > 0) FontWeight.Medium else FontWeight.Normal,
                            )
                        }

                        FlowRow(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(5.dp),
                            verticalArrangement = Arrangement.spacedBy(5.dp),
                        ) {
                            CompactWrapChip(
                                label = "${stringResource(R.string.cal_mod_all)} (${CalibrationCatalog.allSlots.size})",
                                selected = moduleFilter == null,
                                onClick = { onSelectModuleFilter(null) },
                            )
                            SlotModule.entries.forEach { mod ->
                                val count = moduleCounts[mod] ?: 0
                                CompactWrapChip(
                                    label = "${stringResource(mod.labelRes)} ($count)",
                                    selected = moduleFilter == mod,
                                    onClick = { onSelectModuleFilter(mod) },
                                )
                            }
                        }
                    }
                }

                items(filteredSlots, key = { "${it.kind}_${it.key}" }) { slot ->
                    val isSelected = slot.key == selectedSlot.key && slot.kind == selectedSlot.kind
                    val isModified = modifiedMap[slot.key] == true
                    val spec = remember(slot.key, slot.kind) { CalibrationVisualCatalog.specFor(slot) }
                    SlotListRow(
                        slot = slot,
                        visualSpec = spec,
                        isSelected = isSelected,
                        isModified = isModified,
                        onClick = { onSelectSlot(slot) },
                        onJumpToControls = {
                            scope.launch { listState.animateScrollToItem(1) }
                        },
                    )
                }

                item(key = "list_bottom_spacer") {
                    Spacer(Modifier.height(4.dp))
                }
            }

            // 底部固定操作栏：始终可见，不挤压主体纵向滚动区
            HorizontalDivider(color = scheme.outlineVariant.copy(alpha = 0.7f))
            Surface(
                color = scheme.surfaceContainer,
                modifier = Modifier.fillMaxWidth(),
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 8.dp, vertical = 6.dp),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    MaaOutlinedButton(
                        onClick = onResetCurrentSlot,
                        enabled = canResetCurrentSlot,
                        modifier = Modifier.height(38.dp),
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 0.dp),
                    ) {
                        Icon(Icons.Outlined.RestartAlt, contentDescription = null, modifier = Modifier.size(15.dp))
                        Spacer(Modifier.width(3.dp))
                        Text(
                            text = stringResource(R.string.cal_reset_current),
                            style = MaterialTheme.typography.labelSmall,
                            maxLines = 1,
                            softWrap = false,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }

                    MaaOutlinedButton(
                        onClick = onRequestResetAll,
                        enabled = canResetAll,
                        modifier = Modifier.height(38.dp),
                        contentPadding = PaddingValues(horizontal = 8.dp, vertical = 0.dp),
                    ) {
                        Icon(Icons.Outlined.Restore, contentDescription = null, modifier = Modifier.size(15.dp))
                        Spacer(Modifier.width(3.dp))
                        Text(
                            text = stringResource(R.string.cal_reset_all),
                            style = MaterialTheme.typography.labelSmall,
                            maxLines = 1,
                            softWrap = false,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }

                    MaaButton(
                        onClick = onSave,
                        modifier = Modifier
                            .weight(1f)
                            .height(38.dp),
                        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 0.dp),
                    ) {
                        Icon(Icons.Outlined.Save, contentDescription = null, modifier = Modifier.size(15.dp))
                        Spacer(Modifier.width(4.dp))
                        Text(
                            text = stringResource(R.string.common_save),
                            style = MaterialTheme.typography.labelSmall,
                            maxLines = 1,
                            softWrap = false,
                            overflow = TextOverflow.Ellipsis,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun PanelSectionCard(
    content: @Composable () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        shape = RoundedCornerShape(10.dp),
        color = scheme.surfaceContainerLow,
        border = BorderStroke(1.dp, scheme.outlineVariant.copy(alpha = 0.45f)),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 9.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            content()
        }
    }
}

@Composable
private fun CompactToolIcon(
    icon: ImageVector,
    contentDescription: String,
    enabled: Boolean,
    onClick: () -> Unit,
) {
    IconButton(
        onClick = onClick,
        enabled = enabled,
        modifier = Modifier.size(34.dp),
    ) {
        Icon(
            imageVector = icon,
            contentDescription = contentDescription,
            modifier = Modifier.size(19.dp),
        )
    }
}

@Composable
private fun CurrentSlotHeader(
    slot: CalibrationSlot,
    visualSpec: SlotVisualSpec,
    isModified: Boolean,
) {
    val scheme = MaterialTheme.colorScheme
    val isPoint = slot.kind == SlotKind.POINT
    val badgeBg = if (isPoint) scheme.primaryContainer else scheme.tertiaryContainer
    val badgeFg = if (isPoint) scheme.onPrimaryContainer else scheme.onTertiaryContainer

    Row(
        modifier = Modifier.fillMaxWidth(),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(8.dp),
    ) {
        Box(
            modifier = Modifier
                .size(30.dp)
                .clip(RoundedCornerShape(8.dp))
                .background(badgeBg),
            contentAlignment = Alignment.Center,
        ) {
            CalibrationGlyphIcon(
                icon = visualSpec.icon,
                tint = badgeFg,
                modifier = Modifier.size(20.dp),
            )
        }
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = stringResource(slot.labelRes),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = "${if (isPoint) "PT" else "ROI"} · ${stringResource(slot.module.labelRes)} · ${slot.key}",
                style = MaterialTheme.typography.labelSmall,
                color = scheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        SlotStatusBadge(isModified = isModified)
    }
}
