package com.aliothmoon.maafw.ui.calibration

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.ArrowBack
import androidx.compose.material.icons.outlined.CenterFocusWeak
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material.icons.outlined.Visibility
import androidx.compose.material.icons.outlined.VisibilityOff
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.calibration.Anchor
import com.aliothmoon.maafw.calibration.AutoCalibrationResult
import com.aliothmoon.maafw.calibration.AutoCornerCalibrator
import com.aliothmoon.maafw.calibration.CalibrationCatalog
import com.aliothmoon.maafw.calibration.CalibrationProfile
import com.aliothmoon.maafw.calibration.CalibrationProfileDefaults
import com.aliothmoon.maafw.calibration.CalibrationStorage
import com.aliothmoon.maafw.calibration.CalibrationVisualCatalog
import com.aliothmoon.maafw.calibration.CaptureMode
import com.aliothmoon.maafw.calibration.CoordMath
import com.aliothmoon.maafw.calibration.PixelPoint
import com.aliothmoon.maafw.calibration.PixelRect
import com.aliothmoon.maafw.calibration.SafeInsetsPx
import com.aliothmoon.maafw.calibration.SlotKind
import com.aliothmoon.maafw.calibration.SlotModule
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.PetitHelpButton
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.util.Locale

/**
 * 全屏实机框选 / 采图校准界面（自适应横屏左右分栏与竖屏上下分栏）：
 * - 画布区：冻结帧交互画布（双指缩放、平移、语义按钮轮廓与中心准星、眼睛隐藏/显示覆盖层、连拍帧切换）
 * - 控制栏：单一纵向滚动面板（工具栏、当前键位预览大小/范围、3x3 参考边、多行分类筛选、全部 51 键位列表）+ 底部固定操作栏
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
fun CalibrationScreen(
    piRoot: File,
    initialFrames: List<File>,
    detectedInsets: SafeInsetsPx,
    onCapture: suspend (CaptureMode, (Int) -> Unit) -> List<File>,
    onPickImage: () -> Unit,
    onExportZip: () -> Unit,
    onImportZip: () -> Unit,
    onMessage: (String) -> Unit,
    onClose: () -> Unit,
    reloadProfileToken: Int,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()

    var frames by remember(initialFrames) { mutableStateOf(initialFrames) }
    var frameIndex by remember { mutableIntStateOf(0) }
    var activeBitmap by remember { mutableStateOf<Bitmap?>(null) }
    var useSafeInsets by remember {
        mutableStateOf(
            detectedInsets.left > 0 || detectedInsets.top > 0 || detectedInsets.right > 0 || detectedInsets.bottom > 0,
        )
    }
    val effectiveInsets = if (useSafeInsets) detectedInsets else SafeInsetsPx()

    var defaultProfile by remember { mutableStateOf(CalibrationProfileDefaults.builtInDefaultProfile()) }
    var profile by remember { mutableStateOf(CalibrationProfileDefaults.builtInDefaultProfile()) }
    var selectedSlot by remember { mutableStateOf(CalibrationCatalog.pointSlots.first()) }
    var moduleFilter by remember { mutableStateOf<SlotModule?>(null) }
    var panelVisible by remember { mutableStateOf(true) }
    var overlayVisible by remember { mutableStateOf(true) }
    var previewDiameters by remember { mutableStateOf<Map<String, Int>>(emptyMap()) }
    var resetZoomToken by remember { mutableIntStateOf(0) }
    var countdownSeconds by remember { mutableIntStateOf(0) }
    var busyCapturing by remember { mutableStateOf(false) }
    var busyAutoCal by remember { mutableStateOf(false) }
    var autoCalPreview by remember { mutableStateOf<AutoCalibrationResult?>(null) }
    var cropDialogVisible by remember { mutableStateOf(false) }
    var cropRelPath by remember { mutableStateOf("") }
    var resetAllDialogVisible by remember { mutableStateOf(false) }

    val currentFrameFile = frames.getOrNull(frameIndex.coerceIn(0, (frames.size - 1).coerceAtLeast(0)))

    // 加载当前选中帧并回收上一张 Bitmap
    LaunchedEffect(currentFrameFile) {
        val loaded = withContext(Dispatchers.IO) {
            currentFrameFile?.takeIf { it.isFile }?.let { BitmapFactory.decodeFile(it.absolutePath) }
        }
        val prev = activeBitmap
        activeBitmap = loaded
        if (prev != null && prev !== loaded) prev.recycle()
    }
    DisposableEffect(Unit) {
        onDispose {
            activeBitmap?.recycle()
            activeBitmap = null
        }
    }

    val frameW = activeBitmap?.width ?: 1280
    val frameH = activeBitmap?.height ?: 720

    // 帧尺寸变化或外部导入校准包后重新加载对应分辨率的 Profile 与默认基线
    LaunchedEffect(frameW, frameH, reloadProfileToken) {
        val (loadedDefault, loadedProfile) = withContext(Dispatchers.IO) {
            CalibrationStorage.loadDefaultProfile(piRoot) to CalibrationStorage.loadProfile(piRoot, frameW, frameH)
        }
        defaultProfile = loadedDefault
        profile = loadedProfile
    }

    val selectedVisualSpec = remember(selectedSlot.key, selectedSlot.kind) {
        CalibrationVisualCatalog.specFor(selectedSlot)
    }
    val currentPreviewDiameter720 = CalibrationVisualCatalog.clampPreviewDiameter(
        previewDiameters[selectedSlot.key] ?: selectedVisualSpec.defaultPreviewDiameter720,
    )
    val hasCustomPreviewSizeForSelected = previewDiameters.containsKey(selectedSlot.key) &&
        currentPreviewDiameter720 != selectedVisualSpec.defaultPreviewDiameter720

    val currentPointSpec = CalibrationProfileDefaults.effectivePointSpec(profile, defaultProfile, selectedSlot.key)
    val currentRoiSpec = CalibrationProfileDefaults.effectiveRoiSpec(profile, defaultProfile, selectedSlot.key)
    val defaultRoiSpec = defaultProfile.rois[selectedSlot.key] ?: CalibrationProfileDefaults.builtInRois[selectedSlot.key]

    val currentAnchor = when (selectedSlot.kind) {
        SlotKind.POINT -> Anchor.fromWire(currentPointSpec?.anchor ?: selectedSlot.defaultAnchor.wire)
        SlotKind.ROI -> Anchor.fromWire(currentRoiSpec?.anchor ?: selectedSlot.defaultAnchor.wire)
    }

    val currentPixelPoint = if (selectedSlot.kind == SlotKind.POINT) {
        currentPointSpec?.let { CoordMath.pointToPixel(it, frameW, frameH, effectiveInsets) }
            ?: PixelPoint(frameW / 2, frameH / 2)
    } else {
        null
    }

    val currentPixelRoi = if (selectedSlot.kind == SlotKind.ROI) {
        currentRoiSpec?.let { CoordMath.roiToPixel(it, frameW, frameH, effectiveInsets) }
            ?: PixelRect(frameW / 4, frameH / 4, frameW / 4, frameH / 4)
    } else {
        null
    }

    val defaultPixelRoi = if (selectedSlot.kind == SlotKind.ROI) {
        defaultRoiSpec?.let { CoordMath.roiToPixel(it, frameW, frameH, effectiveInsets) }
    } else {
        null
    }

    fun triggerCapture(mode: CaptureMode) {
        if (busyCapturing) return
        busyCapturing = true
        scope.launch {
            try {
                val captured = onCapture(mode) { sec -> countdownSeconds = sec }
                if (captured.isNotEmpty()) {
                    frames = captured
                    frameIndex = 0
                    resetZoomToken++
                    onMessage(context.getString(R.string.cal_msg_captured, captured.size))
                } else {
                    onMessage(context.getString(R.string.cal_msg_capture_empty))
                }
            } finally {
                countdownSeconds = 0
                busyCapturing = false
            }
        }
    }

    fun triggerAutoCal() {
        val bmp = activeBitmap ?: return
        if (busyAutoCal || busyCapturing || bmp.isRecycled) return
        busyAutoCal = true
        scope.launch {
            try {
                val snapshot = runCatching { bmp.copy(Bitmap.Config.ARGB_8888, false) }.getOrNull()
                val analyzed = withContext(Dispatchers.Default) {
                    if (snapshot == null) {
                        Result.failure(IllegalStateException("Failed to snapshot active frame"))
                    } else {
                        try {
                            val baseline = CalibrationStorage.loadDefaultProfile(piRoot)
                            runCatching {
                                AutoCornerCalibrator.analyzeFrame(
                                    width = snapshot.width,
                                    height = snapshot.height,
                                    bitmap = snapshot,
                                    baseProfile = baseline,
                                )
                            }
                        } finally {
                            snapshot.recycle()
                        }
                    }
                }
                analyzed.fold(
                    onSuccess = { autoCalPreview = it },
                    onFailure = { e -> onMessage(context.getString(R.string.cal_msg_error, e.message.orEmpty())) },
                )
            } finally {
                busyAutoCal = false
            }
        }
    }

    fun updatePoint(pt: PixelPoint) {
        val spec = CoordMath.pixelToPoint(
            pt.x.toDouble(),
            pt.y.toDouble(),
            currentAnchor,
            frameW,
            frameH,
            effectiveInsets,
        )
        profile = profile.copy(points = profile.points + (selectedSlot.key to spec))
    }

    fun updateRoi(rect: PixelRect) {
        val spec = CoordMath.pixelToRoi(
            rect,
            currentAnchor,
            frameW,
            frameH,
            effectiveInsets,
        )
        profile = profile.copy(rois = profile.rois + (selectedSlot.key to spec))
    }

    fun switchAnchor(anchor: Anchor) {
        when (selectedSlot.kind) {
            SlotKind.POINT -> {
                val pt = currentPixelPoint ?: return
                val spec = CoordMath.pixelToPoint(
                    pt.x.toDouble(),
                    pt.y.toDouble(),
                    anchor,
                    frameW,
                    frameH,
                    effectiveInsets,
                )
                profile = profile.copy(points = profile.points + (selectedSlot.key to spec))
            }

            SlotKind.ROI -> {
                val rect = currentPixelRoi ?: return
                val spec = CoordMath.pixelToRoi(
                    rect,
                    anchor,
                    frameW,
                    frameH,
                    effectiveInsets,
                )
                profile = profile.copy(rois = profile.rois + (selectedSlot.key to spec))
            }
        }
    }

    fun saveCurrentProfile() {
        scope.launch {
            val saved = withContext(Dispatchers.IO) {
                runCatching { CalibrationStorage.saveProfile(piRoot, frameW, frameH, profile) }
            }
            saved.fold(
                onSuccess = { f -> onMessage(context.getString(R.string.cal_msg_saved, f.name)) },
                onFailure = { e -> onMessage(context.getString(R.string.cal_msg_error, e.message.orEmpty())) },
            )
        }
    }

    val canvasPane: @Composable (Modifier) -> Unit = { paneModifier ->
        Box(modifier = paneModifier) {
            val bmp = activeBitmap
            val imgBitmap = remember(bmp) { bmp?.asImageBitmap() }
            if (imgBitmap != null) {
                CalibrationCanvas(
                    bitmap = imgBitmap,
                    slotKind = selectedSlot.kind,
                    visualSpec = selectedVisualSpec,
                    previewDiameter720 = currentPreviewDiameter720,
                    point = currentPixelPoint,
                    roi = currentPixelRoi,
                    safeInsets = effectiveInsets,
                    onPointChange = ::updatePoint,
                    onRoiChange = ::updateRoi,
                    resetZoomToken = resetZoomToken,
                    overlayVisible = overlayVisible,
                )
            } else {
                Column(
                    modifier = Modifier
                        .align(Alignment.Center)
                        .padding(20.dp),
                    horizontalAlignment = Alignment.CenterHorizontally,
                    verticalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    Text(
                        text = stringResource(R.string.cal_no_frame_hint),
                        color = Color.White,
                        style = MaterialTheme.typography.titleMedium,
                    )
                    FlowRow(
                        horizontalArrangement = Arrangement.spacedBy(8.dp, Alignment.CenterHorizontally),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        MaaButton(onClick = { triggerCapture(CaptureMode.IMMEDIATE) }, enabled = !busyCapturing) {
                            Text(stringResource(R.string.cal_capture_now))
                        }
                        MaaOutlinedButton(onClick = { triggerCapture(CaptureMode.COUNTDOWN_3S) }, enabled = !busyCapturing) {
                            Text(stringResource(R.string.cal_capture_3s))
                        }
                        MaaOutlinedButton(onClick = { triggerCapture(CaptureMode.BURST_5) }, enabled = !busyCapturing) {
                            Text(stringResource(R.string.cal_capture_burst))
                        }
                        MaaOutlinedButton(onClick = onPickImage) {
                            Text(stringResource(R.string.cal_pick_image))
                        }
                    }
                }
            }

            // 顶部悬浮操作条：返回、当前槽位图标+名称、重置缩放、眼睛隐藏/显示覆盖层、展开/收起控制栏
            Surface(
                color = Color(0xCC16181F),
                shape = RoundedCornerShape(12.dp),
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(10.dp),
            ) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(3.dp),
                    modifier = Modifier.padding(horizontal = 6.dp, vertical = 2.dp),
                ) {
                    IconButton(onClick = onClose, modifier = Modifier.size(34.dp)) {
                        Icon(
                            Icons.AutoMirrored.Outlined.ArrowBack,
                            contentDescription = stringResource(R.string.common_back),
                            tint = Color.White,
                        )
                    }
                    CalibrationGlyphIcon(
                        icon = selectedVisualSpec.icon,
                        tint = if (selectedSlot.kind == SlotKind.POINT) Color(0xFF00E676) else Color(0xFFFFB300),
                        modifier = Modifier.size(16.dp),
                    )
                    Spacer(Modifier.width(3.dp))
                    Text(
                        text = "${stringResource(selectedSlot.labelRes)} (${frameW}x${frameH})",
                        color = Color.White,
                        style = MaterialTheme.typography.labelLarge,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.widthIn(max = 220.dp),
                    )
                    IconButton(onClick = { resetZoomToken++ }, modifier = Modifier.size(34.dp)) {
                        Icon(
                            Icons.Outlined.CenterFocusWeak,
                            contentDescription = stringResource(R.string.cal_reset_zoom),
                            tint = Color.White,
                        )
                    }
                    IconButton(onClick = { overlayVisible = !overlayVisible }, modifier = Modifier.size(34.dp)) {
                        Icon(
                            imageVector = if (overlayVisible) Icons.Outlined.Visibility else Icons.Outlined.VisibilityOff,
                            contentDescription = stringResource(R.string.cal_toggle_overlay),
                            tint = if (overlayVisible) Color.White else Color(0xFFFFCA28),
                        )
                    }
                    IconButton(onClick = { panelVisible = !panelVisible }, modifier = Modifier.size(34.dp)) {
                        Icon(
                            imageVector = Icons.Outlined.Tune,
                            contentDescription = stringResource(R.string.cal_toggle_panel),
                            tint = if (panelVisible) Color(0xFF80DEEA) else Color.White,
                        )
                    }
                    PetitHelpButton(
                        workbenchId = "calibration",
                        tint = Color.White,
                        iconButtonSize = 34.dp,
                    )
                }
            }

            // 底部坐标读数、覆盖层隐藏提示与连拍多帧切换条
            Surface(
                color = Color(0xCC16181F),
                shape = RoundedCornerShape(10.dp),
                modifier = Modifier
                    .align(Alignment.BottomStart)
                    .padding(10.dp),
            ) {
                Column(modifier = Modifier.padding(horizontal = 10.dp, vertical = 6.dp)) {
                    val coordLine = when (selectedSlot.kind) {
                        SlotKind.POINT -> {
                            val pt = currentPixelPoint
                            val sp = currentPointSpec
                            if (pt != null && sp != null) {
                                String.format(
                                    Locale.ROOT,
                                    "px=(%d,%d)  %s=(%.2f, %.2f)  Ø%d",
                                    pt.x,
                                    pt.y,
                                    sp.anchor,
                                    sp.dx,
                                    sp.dy,
                                    currentPreviewDiameter720,
                                )
                            } else {
                                "px=(${pt?.x ?: 0},${pt?.y ?: 0})"
                            }
                        }

                        SlotKind.ROI -> {
                            val r = currentPixelRoi
                            val sp = currentRoiSpec
                            if (r != null && sp != null) {
                                String.format(
                                    Locale.ROOT,
                                    "px=[%d,%d %dx%d]  %s=[%.1f,%.1f %.1fx%.1f]",
                                    r.x,
                                    r.y,
                                    r.w,
                                    r.h,
                                    sp.anchor,
                                    sp.x,
                                    sp.y,
                                    sp.w,
                                    sp.h,
                                )
                            } else {
                                "px=[${r?.x ?: 0},${r?.y ?: 0} ${r?.w ?: 0}x${r?.h ?: 0}]"
                            }
                        }
                    }
                    Text(
                        text = coordLine,
                        color = Color(0xFF90CAF9),
                        style = MaterialTheme.typography.labelSmall,
                    )

                    if (!overlayVisible) {
                        Spacer(Modifier.height(2.dp))
                        Text(
                            text = stringResource(R.string.cal_overlay_hidden_hint),
                            color = Color(0xFFFFCA28),
                            style = MaterialTheme.typography.labelSmall,
                        )
                    }

                    if (frames.size > 1) {
                        Spacer(Modifier.height(4.dp))
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp),
                        ) {
                            frames.indices.forEach { idx ->
                                val selected = idx == frameIndex
                                Box(
                                    modifier = Modifier
                                        .clip(RoundedCornerShape(6.dp))
                                        .background(
                                            if (selected) MaterialTheme.colorScheme.primary else Color(0xFF2B2F3A),
                                        )
                                        .clickable { frameIndex = idx }
                                        .padding(horizontal = 8.dp, vertical = 3.dp),
                                ) {
                                    Text(
                                        text = "${idx + 1}/${frames.size}",
                                        color = if (selected) MaterialTheme.colorScheme.onPrimary else Color.White,
                                        style = MaterialTheme.typography.labelSmall,
                                    )
                                }
                            }
                        }
                    }
                }
            }

            // 3 秒倒计时遮罩
            if (countdownSeconds > 0) {
                Box(
                    modifier = Modifier
                        .fillMaxSize()
                        .background(Color(0x66000000)),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        text = countdownSeconds.toString(),
                        color = Color.White,
                        style = MaterialTheme.typography.displayLarge,
                        fontWeight = FontWeight.Bold,
                    )
                }
            }
        }
    }

    val controlPanelPane: @Composable (Modifier) -> Unit = { panelModifier ->
        CalibrationControlPanel(
            profile = profile,
            defaultProfile = defaultProfile,
            selectedSlot = selectedSlot,
            selectedVisualSpec = selectedVisualSpec,
            currentAnchor = currentAnchor,
            previewDiameter720 = currentPreviewDiameter720,
            hasCustomPreviewSizeForSelected = hasCustomPreviewSizeForSelected,
            hasAnyCustomPreviewSize = previewDiameters.isNotEmpty(),
            currentPixelRoi = currentPixelRoi,
            defaultPixelRoi = defaultPixelRoi,
            frameW = frameW,
            frameH = frameH,
            hasFrame = activeBitmap != null,
            moduleFilter = moduleFilter,
            useSafeInsets = useSafeInsets,
            effectiveInsets = effectiveInsets,
            busyCapturing = busyCapturing,
            busyAutoCal = busyAutoCal,
            onCapture = ::triggerCapture,
            onPickImage = onPickImage,
            onExportZip = onExportZip,
            onImportZip = onImportZip,
            onAutoCal = ::triggerAutoCal,
            onToggleSafeInsets = { useSafeInsets = it },
            onSelectAnchor = ::switchAnchor,
            onPreviewDiameterChange = { newDiameter ->
                val clamped = CalibrationVisualCatalog.clampPreviewDiameter(newDiameter)
                previewDiameters = if (clamped == selectedVisualSpec.defaultPreviewDiameter720) {
                    previewDiameters - selectedSlot.key
                } else {
                    previewDiameters + (selectedSlot.key to clamped)
                }
            },
            onResetPreviewDiameter = {
                previewDiameters = previewDiameters - selectedSlot.key
            },
            onResizeRoi = { newW, newH ->
                val cur = currentPixelRoi ?: return@CalibrationControlPanel
                val updated = CalibrationProfileDefaults.resizeRoiAroundCenter(
                    current = cur,
                    newWidth = newW,
                    newHeight = newH,
                    frameWidth = frameW,
                    frameHeight = frameH,
                )
                updateRoi(updated)
            },
            onResetRoiSize = {
                val cur = currentPixelRoi ?: return@CalibrationControlPanel
                val def = defaultPixelRoi ?: return@CalibrationControlPanel
                val updated = CalibrationProfileDefaults.resizeRoiAroundCenter(
                    current = cur,
                    newWidth = def.w,
                    newHeight = def.h,
                    frameWidth = frameW,
                    frameHeight = frameH,
                )
                updateRoi(updated)
            },
            onCropTemplate = {
                cropRelPath = selectedSlot.defaultTemplateRelPath.ifBlank { "${selectedSlot.key}.png" }
                cropDialogVisible = true
            },
            onSelectModuleFilter = { moduleFilter = it },
            onSelectSlot = { selectedSlot = it },
            onResetCurrentSlot = {
                profile = CalibrationProfileDefaults.resetSlot(profile, defaultProfile, selectedSlot)
                previewDiameters = previewDiameters - selectedSlot.key
                onMessage(
                    context.getString(
                        R.string.cal_msg_reset_slot,
                        context.getString(selectedSlot.labelRes),
                    ),
                )
            },
            onRequestResetAll = { resetAllDialogVisible = true },
            onSave = ::saveCurrentProfile,
            modifier = panelModifier,
        )
    }

    BoxWithConstraints(
        modifier = Modifier
            .fillMaxSize()
            .background(Color(0xFF101216)),
    ) {
        val isLandscape = maxWidth >= maxHeight || maxWidth >= 560.dp
        if (isLandscape) {
            val panelWidth = (maxWidth * 0.37f).coerceIn(292.dp, 348.dp)
            Row(modifier = Modifier.fillMaxSize()) {
                canvasPane(
                    Modifier
                        .weight(1f)
                        .fillMaxHeight(),
                )
                if (panelVisible) {
                    controlPanelPane(
                        Modifier
                            .width(panelWidth)
                            .fillMaxHeight(),
                    )
                }
            }
        } else {
            Column(modifier = Modifier.fillMaxSize()) {
                canvasPane(
                    Modifier
                        .weight(if (panelVisible) 0.45f else 1f)
                        .fillMaxWidth(),
                )
                if (panelVisible) {
                    controlPanelPane(
                        Modifier
                            .weight(0.55f)
                            .fillMaxWidth(),
                    )
                }
            }
        }
    }

    // 重置全部键位二次确认对话框
    if (resetAllDialogVisible) {
        ResetAllConfirmDialog(
            totalSlots = CalibrationCatalog.allSlots.size,
            modifiedCount = CalibrationProfileDefaults.modifiedSlotCount(profile, defaultProfile),
            onConfirm = {
                resetAllDialogVisible = false
                profile = CalibrationProfileDefaults.resetAll(profile, defaultProfile)
                previewDiameters = emptyMap()
                onMessage(context.getString(R.string.cal_msg_reset_all))
            },
            onDismiss = { resetAllDialogVisible = false },
        )
    }

    // 裁剪 ROI 模板 PNG 对话框
    if (cropDialogVisible) {
        val bmp = activeBitmap
        val rect = currentPixelRoi
        CropTemplateDialog(
            cropRelPath = cropRelPath,
            onPathChange = { cropRelPath = it },
            onConfirm = {
                cropDialogVisible = false
                if (bmp != null && rect != null) {
                    scope.launch {
                        val res = withContext(Dispatchers.IO) {
                            runCatching { CalibrationStorage.saveCroppedTemplate(piRoot, bmp, rect, cropRelPath) }
                        }
                        res.fold(
                            onSuccess = { f -> onMessage(context.getString(R.string.cal_msg_template_saved, f.name)) },
                            onFailure = { e -> onMessage(context.getString(R.string.cal_msg_error, e.message.orEmpty())) },
                        )
                    }
                }
            },
            onDismiss = { cropDialogVisible = false },
        )
    }

    // 四角自动校准预览对话框
    autoCalPreview?.let { preview ->
        AutoCalibrationPreviewDialog(
            preview = preview,
            onConfirm = {
                autoCalPreview = null
                // AutoCornerCalibrator 已将安全边距反算进零 inset MatchHeight 偏移，关闭额外安全区防双重偏移
                useSafeInsets = false
                profile = preview.profile
                scope.launch {
                    val saved = withContext(Dispatchers.IO) {
                        runCatching {
                            CalibrationStorage.saveProfile(
                                piRoot,
                                preview.frameWidth,
                                preview.frameHeight,
                                preview.profile,
                            )
                        }
                    }
                    saved.fold(
                        onSuccess = { f ->
                            onMessage(context.getString(R.string.cal_auto_msg_applied, f.name))
                        },
                        onFailure = { e ->
                            onMessage(context.getString(R.string.cal_msg_error, e.message.orEmpty()))
                        },
                    )
                }
            },
            onDismiss = { autoCalPreview = null },
        )
    }
}
