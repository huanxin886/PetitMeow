package com.aliothmoon.maafw.ui.crop

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Add
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material.icons.outlined.Eco
import androidx.compose.material.icons.outlined.Remove
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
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
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.crop.CropCatalog
import com.aliothmoon.maafw.crop.CropDef
import com.aliothmoon.maafw.crop.CropFormationAndRadiantEngine
import com.aliothmoon.maafw.crop.CropFormationId
import com.aliothmoon.maafw.crop.CropMutantDef
import com.aliothmoon.maafw.crop.FormationCellKind
import com.aliothmoon.maafw.crop.MutantColorTag
import com.aliothmoon.maafw.crop.RadiantEvalEntry
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaIcons
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaChoiceChip
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaToneBadge
import com.aliothmoon.maafw.ui.handbook.HandbookFlowerIcon
import com.aliothmoon.maafw.ui.handbook.HandbookItemIcon
import java.util.Locale
import kotlin.math.roundToInt

/**
 * Tab 2：焕彩果王诱变模拟器（5 档保底计数 + 4 款概率卡片 + 九宫格周围 1 格模拟器 + 诱变植物速查 + 4 种标准阵型图解）。
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun CropRadiantTab(
    state: CropWorkbenchUiState,
    languageTag: String,
    onSelectCrop: (seedId: Int, mutantIndex: Int) -> Unit,
    onSelectMutant: (Int) -> Unit,
    onOpenDetail: (Int) -> Unit,
    onPityChange: (Int) -> Unit,
    onSimulateInduce: (Int) -> Unit,
    onSelectBrush: (MutantColorTag?) -> Unit,
    onTapNineGridCell: (Int) -> Unit,
    onAdjustSurrounding: (MutantColorTag, Int) -> Unit,
    onResetSurrounding: () -> Unit,
    onSelectFormation: (CropFormationId) -> Unit,
    onJumpToFlower: ((family: FlowerFamilyId, color: FlowerColorId) -> Unit)?,
) {
    val pagePad = MaaTheme.style.layout.pageHorizontalPadding
    val selectedCrop = state.radiantCrop
    val selectedMutant = state.radiantMutant
    val radiantEval = state.radiantEval

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(
            start = pagePad,
            end = pagePad,
            top = MaaDesignTokens.Spacing.sm,
            bottom = 28.dp,
        ),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.md),
    ) {
        // 1. 17 种作物选择器
        item(key = "crop_selector") {
            MaaCard(
                title = stringResource(R.string.crop_hb_select_crop_title),
                trailing = {
                    TextButton(onClick = { onOpenDetail(selectedCrop.seedId) }) {
                        Text(text = stringResource(R.string.crop_hb_view_details))
                    }
                },
            ) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState()),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    CropCatalog.ALL_CROPS.forEach { crop ->
                        val active = crop.seedId == selectedCrop.seedId
                        val ownedMutants = crop.mutants.count { it.fruitId in state.progress.ownedFruitIds }
                        val label = if (ownedMutants > 0) {
                            "${crop.localizedName(languageTag)} $ownedMutants/${crop.mutants.size}"
                        } else {
                            crop.localizedName(languageTag)
                        }
                        MaaChoiceChip(
                            label = label,
                            selected = active,
                            onClick = { onSelectCrop(crop.seedId, 0) },
                            leading = {
                                HandbookItemIcon(
                                    itemName = crop.name,
                                    size = 18.dp,
                                    fallback = {
                                        Icon(
                                            imageVector = Icons.Outlined.Eco,
                                            contentDescription = null,
                                            modifier = Modifier.size(14.dp),
                                        )
                                    },
                                )
                            },
                        )
                    }
                }
                Text(
                    text = stringResource(
                        R.string.crop_hb_crop_meta_fmt,
                        selectedCrop.localizedName(languageTag),
                        selectedCrop.basePrice,
                        selectedCrop.kingPrice,
                        selectedCrop.materialPrice,
                    ),
                    style = MaterialTheme.typography.bodySmall.copy(fontFeatureSettings = "tnum"),
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        // 2. 保底计数器（0..4 -> 10%/20%/50%/60%/100%）
        item(key = "pity_counter") {
            val palette = MaaTheme.palette
            MaaCard(
                title = stringResource(R.string.crop_hb_pity_title),
                trailing = {
                    MaaToneBadge(
                        text = stringResource(
                            R.string.crop_hb_next_radiant_chance_fmt,
                            (radiantEval.radiantTriggerProb * 100.0).roundToInt(),
                        ),
                        tone = if (state.progress.radiantPityCount >= 4) palette.success else palette.info,
                    )
                },
            ) {
                Text(
                    text = stringResource(R.string.crop_hb_pity_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    CropFormationAndRadiantEngine.RADIANT_PITY_TABLE.forEach { row ->
                        val active = state.progress.radiantPityCount == row.commonCount
                        Surface(
                            modifier = Modifier
                                .weight(1f)
                                .clip(RoundedCornerShape(10.dp))
                                .clickable { onPityChange(row.commonCount) },
                            shape = RoundedCornerShape(10.dp),
                            color = if (active) {
                                MaterialTheme.colorScheme.primaryContainer
                            } else {
                                MaterialTheme.colorScheme.surfaceVariant.copy(alpha = 0.5f)
                            },
                            border = BorderStroke(
                                width = if (active) 1.5.dp else 1.dp,
                                color = if (active) {
                                    MaterialTheme.colorScheme.primary
                                } else {
                                    MaterialTheme.colorScheme.outlineVariant
                                },
                            ),
                        ) {
                            Column(
                                modifier = Modifier.padding(vertical = 8.dp, horizontal = 4.dp),
                                horizontalAlignment = Alignment.CenterHorizontally,
                                verticalArrangement = Arrangement.spacedBy(2.dp),
                            ) {
                                Text(
                                    text = stringResource(R.string.crop_hb_pity_streak_fmt, row.commonCount),
                                    style = MaterialTheme.typography.labelSmall,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                    color = if (active) {
                                        MaterialTheme.colorScheme.onPrimaryContainer
                                    } else {
                                        MaterialTheme.colorScheme.onSurfaceVariant
                                    },
                                )
                                Text(
                                    text = "${row.radiantPct}%",
                                    style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                                    fontWeight = FontWeight.Bold,
                                    color = if (active) {
                                        MaterialTheme.colorScheme.onPrimaryContainer
                                    } else {
                                        MaterialTheme.colorScheme.onSurface
                                    },
                                )
                            }
                        }
                    }
                }
            }
        }

        // 3. 4 款焕彩果王诱变分布卡片
        item(key = "radiant_variants") {
            MaaCard(
                title = stringResource(
                    R.string.crop_hb_radiant_variants_title_fmt,
                    selectedCrop.localizedName(languageTag),
                ),
            ) {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    radiantEval.entries.forEachIndexed { idx, entry ->
                        RadiantVariantCard(
                            entry = entry,
                            languageTag = languageTag,
                            selected = idx == state.radiantMutantIndex,
                            owned = entry.mutant.fruitId in state.progress.ownedFruitIds,
                            onSelect = { onSelectMutant(idx) },
                            onSimulate = { onSimulateInduce(idx) },
                        )
                    }
                }
            }
        }

        // 4. 九宫格周围 1 格颜色植株交互模拟器
        item(key = "nine_grid_simulator") {
            NineGridColorSimulatorCard(
                selectedCrop = selectedCrop,
                nineGrid = state.nineGrid,
                surroundingTags = state.surroundingTags,
                selectedBrush = state.selectedBrush,
                outerPlacedCount = state.outerPlacedCount,
                languageTag = languageTag,
                onSelectBrush = onSelectBrush,
                onTapCell = onTapNineGridCell,
                onAdjustCount = onAdjustSurrounding,
                onReset = onResetSurrounding,
            )
        }

        // 5. 目标焕彩诱变植株速查（含跳转花朵杂交工作台）
        item(key = "induce_plants") {
            InducePlantsLookupCard(
                selectedMutant = selectedMutant,
                languageTag = languageTag,
                onJumpToFlower = onJumpToFlower,
            )
        }

        // 6. 4 种标准种植阵型图解
        item(key = "formation_guide") {
            CropFormationGuideCard(
                selectedCrop = selectedCrop,
                selectedMutant = selectedMutant,
                formationId = state.formationId,
                languageTag = languageTag,
                onSelectFormation = onSelectFormation,
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun RadiantVariantCard(
    entry: RadiantEvalEntry,
    languageTag: String,
    selected: Boolean,
    owned: Boolean,
    onSelect: () -> Unit,
    onSimulate: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val sharePct = entry.shareWhenRadiant * 100.0
    val overallPct = entry.overallProb * 100.0

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(RoundedCornerShape(12.dp))
            .clickable(onClick = onSelect),
        shape = RoundedCornerShape(12.dp),
        color = if (selected) {
            scheme.primaryContainer.copy(alpha = 0.45f)
        } else {
            scheme.surfaceVariant.copy(alpha = 0.35f)
        },
        border = BorderStroke(
            width = if (selected) 1.5.dp else 1.dp,
            color = if (selected) scheme.primary else scheme.outlineVariant,
        ),
    ) {
        Column(
            modifier = Modifier.padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Row(
                    modifier = Modifier.weight(1f),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    HandbookItemIcon(
                        itemName = entry.mutant.name,
                        size = 30.dp,
                        fallback = {
                            Icon(
                                imageVector = Icons.Outlined.Eco,
                                contentDescription = null,
                                tint = scheme.primary,
                                modifier = Modifier.size(22.dp),
                            )
                        },
                    )
                    Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(5.dp),
                        ) {
                            Text(
                                text = entry.mutant.localizedName(languageTag),
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.Bold,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                            if (entry.mutant.isMaterial) {
                                MaaToneBadge(
                                    text = stringResource(R.string.crop_hb_rare_material_tag),
                                    tone = palette.warning,
                                )
                            }
                            if (owned) {
                                Icon(
                                    imageVector = Icons.Outlined.Check,
                                    contentDescription = null,
                                    tint = palette.success.content,
                                    modifier = Modifier.size(15.dp),
                                )
                            }
                        }
                        Text(
                            text = stringResource(R.string.crop_hb_coins_fmt, entry.mutant.price),
                            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                            color = scheme.onSurfaceVariant,
                        )
                    }
                }

                MaaOutlinedButton(
                    onClick = onSimulate,
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
                ) {
                    Text(
                        text = stringResource(R.string.crop_hb_simulate_induce),
                        style = MaterialTheme.typography.labelMedium,
                    )
                }
            }

            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(6.dp),
                verticalArrangement = Arrangement.spacedBy(4.dp),
                itemVerticalAlignment = Alignment.CenterVertically,
            ) {
                Text(
                    text = stringResource(R.string.crop_hb_need_around_fmt, entry.mutant.tagThreshold),
                    style = MaterialTheme.typography.labelSmall,
                    color = scheme.onSurfaceVariant,
                )
                entry.mutant.colorTags.forEach { tag ->
                    MutantColorTagPill(tag = tag, languageTag = languageTag)
                }
                MaaToneBadge(
                    text = "${entry.matchedCount}/${entry.mutant.tagThreshold} " + stringResource(
                        if (entry.boosted) R.string.crop_hb_boost_active
                        else R.string.crop_hb_boost_inactive,
                    ),
                    tone = if (entry.boosted) palette.success else palette.neutral,
                )
            }

            Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(R.string.crop_hb_radiant_share_label),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                    Text(
                        text = String.format(Locale.US, "%.1f%%", sharePct),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                    )
                }
                LinearProgressIndicator(
                    progress = { entry.shareWhenRadiant.toFloat().coerceIn(0f, 1f) },
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(6.dp)
                        .clip(RoundedCornerShape(3.dp)),
                    color = if (entry.boosted) palette.success.content else scheme.primary,
                )
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    Text(
                        text = stringResource(R.string.crop_hb_variant_given_king),
                        style = MaterialTheme.typography.labelSmall,
                        color = scheme.onSurfaceVariant,
                    )
                    Text(
                        text = String.format(Locale.US, "%.1f%%", overallPct),
                        style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
                        fontWeight = FontWeight.Bold,
                        color = scheme.primary,
                    )
                }
            }
        }
    }
}

@Composable
private fun MutantColorTagPill(
    tag: MutantColorTag,
    languageTag: String,
) {
    val scheme = MaterialTheme.colorScheme
    Surface(
        shape = RoundedCornerShape(999.dp),
        color = scheme.surface,
        border = BorderStroke(1.dp, scheme.outlineVariant),
    ) {
        Row(
            modifier = Modifier.padding(horizontal = 7.dp, vertical = 3.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(4.dp),
        ) {
            Box(
                modifier = Modifier
                    .size(8.dp)
                    .clip(CircleShape)
                    .background(Color(tag.bgHex)),
            )
            Text(
                text = tag.localizedLabel(languageTag),
                style = MaterialTheme.typography.labelSmall,
                fontWeight = FontWeight.SemiBold,
            )
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NineGridColorSimulatorCard(
    selectedCrop: CropDef,
    nineGrid: List<MutantColorTag?>,
    surroundingTags: Map<MutantColorTag, Int>,
    selectedBrush: MutantColorTag?,
    outerPlacedCount: Int,
    languageTag: String,
    onSelectBrush: (MutantColorTag?) -> Unit,
    onTapCell: (Int) -> Unit,
    onAdjustCount: (MutantColorTag, Int) -> Unit,
    onReset: () -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    MaaCard(
        title = stringResource(R.string.crop_hb_nine_grid_title),
        trailing = {
            TextButton(onClick = onReset) {
                Text(text = stringResource(R.string.crop_hb_reset_zero))
            }
        },
    ) {
        Text(
            text = stringResource(R.string.crop_hb_nine_grid_hint),
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )

        // 画笔选择栏
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            MutantColorTag.entries.forEach { tag ->
                MaaChoiceChip(
                    label = tag.localizedLabel(languageTag),
                    selected = selectedBrush == tag,
                    onClick = { onSelectBrush(tag) },
                    leading = {
                        Box(
                            modifier = Modifier
                                .size(8.dp)
                                .clip(CircleShape)
                                .background(Color(tag.bgHex)),
                        )
                    },
                )
            }
            MaaChoiceChip(
                label = stringResource(R.string.crop_hb_nine_grid_brush_erase),
                selected = selectedBrush == null,
                onClick = { onSelectBrush(null) },
            )
        }

        // 交互式 3×3 九宫格（索引 4 为中心果王，其余 8 格点击即放置/清除颜色植株）
        Box(
            modifier = Modifier.fillMaxWidth(),
            contentAlignment = Alignment.Center,
        ) {
            Column(
                modifier = Modifier.widthIn(max = 240.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                for (row in 0..<3) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        for (col in 0..<3) {
                            val idx = row * 3 + col
                            val isCenter = idx == CropFormationAndRadiantEngine.NINE_GRID_CENTER_INDEX
                            val cellTag = nineGrid.getOrNull(idx)
                            Surface(
                                modifier = Modifier
                                    .weight(1f)
                                    .aspectRatio(1f)
                                    .clip(RoundedCornerShape(10.dp))
                                    .then(
                                        if (!isCenter) Modifier.clickable { onTapCell(idx) } else Modifier,
                                    ),
                                shape = RoundedCornerShape(10.dp),
                                color = when {
                                    isCenter -> scheme.primaryContainer
                                    cellTag != null -> Color(cellTag.bgHex)
                                    else -> scheme.surfaceVariant.copy(alpha = 0.5f)
                                },
                                border = BorderStroke(
                                    width = if (isCenter) 1.5.dp else 1.dp,
                                    color = if (isCenter) scheme.primary else scheme.outlineVariant,
                                ),
                            ) {
                                Box(
                                    modifier = Modifier.fillMaxSize(),
                                    contentAlignment = Alignment.Center,
                                ) {
                                    when {
                                        isCenter -> Column(
                                            horizontalAlignment = Alignment.CenterHorizontally,
                                            verticalArrangement = Arrangement.spacedBy(2.dp),
                                        ) {
                                            HandbookItemIcon(
                                                itemName = selectedCrop.name,
                                                size = 24.dp,
                                                fallback = {
                                                    Icon(
                                                        imageVector = Icons.Outlined.Eco,
                                                        contentDescription = null,
                                                        tint = scheme.onPrimaryContainer,
                                                        modifier = Modifier.size(18.dp),
                                                    )
                                                },
                                            )
                                            Text(
                                                text = stringResource(R.string.crop_hb_nine_grid_center_king),
                                                style = MaterialTheme.typography.labelSmall,
                                                fontWeight = FontWeight.Bold,
                                                color = scheme.onPrimaryContainer,
                                            )
                                        }

                                        cellTag != null -> Text(
                                            text = cellTag.localizedShort(languageTag),
                                            style = MaterialTheme.typography.titleSmall,
                                            fontWeight = FontWeight.Bold,
                                            color = Color(cellTag.fgHex),
                                        )

                                        else -> Text(
                                            text = "+",
                                            style = MaterialTheme.typography.titleMedium,
                                            color = scheme.onSurfaceVariant,
                                        )
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        Text(
            text = stringResource(R.string.crop_hb_nine_grid_placed_fmt, outerPlacedCount),
            style = MaterialTheme.typography.labelSmall.copy(fontFeatureSettings = "tnum"),
            color = scheme.onSurfaceVariant,
        )

        // 同步颜色计数器（支持 +/- 微调）
        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
            MutantColorTag.entries.forEach { tag ->
                val count = surroundingTags[tag] ?: 0
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .clip(RoundedCornerShape(10.dp))
                        .background(scheme.surfaceVariant.copy(alpha = 0.35f))
                        .padding(horizontal = 10.dp, vertical = 4.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.SpaceBetween,
                ) {
                    MutantColorTagPill(tag = tag, languageTag = languageTag)
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        IconButton(
                            onClick = { onAdjustCount(tag, -1) },
                            enabled = count > 0,
                            modifier = Modifier.size(32.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Remove,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                        }
                        Text(
                            text = count.toString(),
                            style = MaterialTheme.typography.titleSmall.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                            modifier = Modifier.widthIn(min = 24.dp),
                            textAlign = TextAlign.Center,
                        )
                        IconButton(
                            onClick = { onAdjustCount(tag, +1) },
                            enabled = outerPlacedCount < CropFormationAndRadiantEngine.MAX_SURROUNDING_SLOTS,
                            modifier = Modifier.size(32.dp),
                        ) {
                            Icon(
                                imageVector = Icons.Outlined.Add,
                                contentDescription = null,
                                modifier = Modifier.size(16.dp),
                            )
                        }
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun InducePlantsLookupCard(
    selectedMutant: CropMutantDef,
    languageTag: String,
    onJumpToFlower: ((family: FlowerFamilyId, color: FlowerColorId) -> Unit)?,
) {
    val scheme = MaterialTheme.colorScheme
    MaaCard(
        title = stringResource(
            R.string.crop_hb_induce_plants_title_fmt,
            selectedMutant.localizedName(languageTag),
        ),
    ) {
        selectedMutant.colorTags.forEach { tag ->
            val info = CropCatalog.colorTagInfo(tag)
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = scheme.surfaceVariant.copy(alpha = 0.35f),
                border = BorderStroke(1.dp, scheme.outlineVariant),
            ) {
                Column(
                    modifier = Modifier.padding(10.dp),
                    verticalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween,
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        MutantColorTagPill(tag = tag, languageTag = languageTag)
                        Text(
                            text = stringResource(
                                R.string.crop_hb_need_count_around_king_fmt,
                                selectedMutant.tagThreshold,
                            ),
                            style = MaterialTheme.typography.labelSmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }

                    if (info.flowerLinks.isNotEmpty()) {
                        Text(
                            text = stringResource(
                                if (onJumpToFlower != null) R.string.crop_hb_tag_flowers_jump_hint
                                else R.string.crop_hb_tag_flowers_label,
                            ),
                            style = MaterialTheme.typography.labelSmall,
                            fontWeight = FontWeight.SemiBold,
                            color = scheme.onSurfaceVariant,
                        )
                        FlowRow(
                            horizontalArrangement = Arrangement.spacedBy(6.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp),
                        ) {
                            info.flowerLinks.forEach { link ->
                                val flowerName = FlowerCatalog.getFlowerIconName(link.family, link.color)
                                val colorNameZh = FlowerCatalog.getFlowerZhColorName(link.family, link.color)
                                Surface(
                                    shape = RoundedCornerShape(10.dp),
                                    color = scheme.surface,
                                    border = BorderStroke(1.dp, scheme.outlineVariant),
                                    modifier = Modifier
                                        .clip(RoundedCornerShape(10.dp))
                                        .then(
                                            if (onJumpToFlower != null) {
                                                Modifier.clickable { onJumpToFlower(link.family, link.color) }
                                            } else {
                                                Modifier
                                            },
                                        ),
                                ) {
                                    Row(
                                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 5.dp),
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.spacedBy(4.dp),
                                    ) {
                                        HandbookFlowerIcon(
                                            familyId = link.family.id,
                                            familyNameZh = link.family.zhName,
                                            colorId = link.color.id,
                                            colorNameZh = colorNameZh,
                                            size = 18.dp,
                                            fallback = {
                                                Box(
                                                    modifier = Modifier
                                                        .size(8.dp)
                                                        .clip(CircleShape)
                                                        .background(Color(tag.bgHex)),
                                                )
                                            },
                                        )
                                        Text(
                                            text = flowerName,
                                            style = MaterialTheme.typography.labelSmall,
                                            fontWeight = FontWeight.Medium,
                                        )
                                        if (onJumpToFlower != null) {
                                            Icon(
                                                imageVector = MaaIcons.ExternalLink,
                                                contentDescription = null,
                                                tint = scheme.onSurfaceVariant,
                                                modifier = Modifier.size(12.dp),
                                            )
                                        }
                                    }
                                }
                            }
                        }
                    }

                    if (info.treesAndBushes.isNotEmpty()) {
                        Text(
                            text = "${stringResource(R.string.crop_hb_tag_trees_label)}: ${info.treesAndBushes.take(6).joinToString(" · ")}",
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                    if (info.crops.isNotEmpty()) {
                        Text(
                            text = "${stringResource(R.string.crop_hb_tag_crops_label)}: ${info.crops.joinToString(" · ")}",
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.onSurfaceVariant,
                        )
                    }
                    if (info.treesAndBushes.isEmpty() && info.crops.isEmpty()) {
                        Text(
                            text = stringResource(R.string.crop_hb_flowers_only_warning),
                            style = MaterialTheme.typography.bodySmall,
                            color = scheme.primary,
                        )
                    }
                }
            }
        }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun CropFormationGuideCard(
    selectedCrop: CropDef,
    selectedMutant: CropMutantDef,
    formationId: CropFormationId,
    languageTag: String,
    onSelectFormation: (CropFormationId) -> Unit,
) {
    val scheme = MaterialTheme.colorScheme
    val palette = MaaTheme.palette
    val primaryTag = selectedMutant.colorTags.firstOrNull() ?: MutantColorTag.RED
    val cells = CropFormationAndRadiantEngine.formationCells(formationId)
    val shortCropName = selectedCrop.localizedName(languageTag).take(3)

    MaaCard(title = stringResource(R.string.crop_hb_formations_title)) {
        FlowRow(
            horizontalArrangement = Arrangement.spacedBy(6.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            listOf(
                CropFormationId.GIANT to R.string.crop_hb_form_giant,
                CropFormationId.ALIEN to R.string.crop_hb_form_alien,
                CropFormationId.KING to R.string.crop_hb_form_king,
                CropFormationId.RADIANT to R.string.crop_hb_form_radiant,
            ).forEach { (id, labelRes) ->
                MaaChoiceChip(
                    label = stringResource(labelRes),
                    selected = formationId == id,
                    onClick = { onSelectFormation(id) },
                )
            }
        }

        Box(
            modifier = Modifier.fillMaxWidth(),
            contentAlignment = Alignment.Center,
        ) {
            Column(
                modifier = Modifier.widthIn(max = 228.dp),
                verticalArrangement = Arrangement.spacedBy(6.dp),
            ) {
                for (row in 0..<3) {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        for (col in 0..<3) {
                            val cell = cells[row * 3 + col]
                            val bgColor = when (cell) {
                                FormationCellKind.EMPTY -> scheme.surfaceVariant.copy(alpha = 0.4f)
                                FormationCellKind.CENTER,
                                FormationCellKind.PENDING_SEED,
                                FormationCellKind.KING,
                                -> scheme.primaryContainer
                                FormationCellKind.OTHER_CROP,
                                FormationCellKind.ALIEN,
                                FormationCellKind.ALIEN_SHORT,
                                -> palette.warning.container
                                FormationCellKind.COLOR_PLANT -> Color(primaryTag.bgHex)
                                FormationCellKind.SAME_CROP,
                                FormationCellKind.GIANT,
                                FormationCellKind.GIANT_SHORT,
                                -> palette.success.container
                            }
                            val fgColor = when (cell) {
                                FormationCellKind.EMPTY -> scheme.onSurfaceVariant
                                FormationCellKind.CENTER,
                                FormationCellKind.PENDING_SEED,
                                FormationCellKind.KING,
                                -> scheme.onPrimaryContainer
                                FormationCellKind.OTHER_CROP,
                                FormationCellKind.ALIEN,
                                FormationCellKind.ALIEN_SHORT,
                                -> palette.warning.content
                                FormationCellKind.COLOR_PLANT -> Color(primaryTag.fgHex)
                                FormationCellKind.SAME_CROP,
                                FormationCellKind.GIANT,
                                FormationCellKind.GIANT_SHORT,
                                -> palette.success.content
                            }
                            val label = when (cell) {
                                FormationCellKind.EMPTY -> stringResource(R.string.crop_hb_cell_empty)
                                FormationCellKind.CENTER,
                                FormationCellKind.SAME_CROP,
                                -> shortCropName
                                FormationCellKind.OTHER_CROP -> stringResource(R.string.crop_hb_cell_other)
                                FormationCellKind.GIANT -> stringResource(R.string.crop_hb_cell_giant)
                                FormationCellKind.ALIEN -> stringResource(R.string.crop_hb_cell_alien)
                                FormationCellKind.PENDING_SEED -> stringResource(R.string.crop_hb_cell_pending)
                                FormationCellKind.KING -> stringResource(R.string.crop_hb_cell_king_short)
                                FormationCellKind.GIANT_SHORT -> stringResource(R.string.crop_hb_cell_giant_short)
                                FormationCellKind.ALIEN_SHORT -> stringResource(R.string.crop_hb_cell_alien_short)
                                FormationCellKind.COLOR_PLANT -> primaryTag.localizedShort(languageTag)
                            }
                            Surface(
                                modifier = Modifier
                                    .weight(1f)
                                    .aspectRatio(1f),
                                shape = RoundedCornerShape(10.dp),
                                color = bgColor,
                                border = BorderStroke(1.dp, scheme.outlineVariant),
                            ) {
                                Box(
                                    modifier = Modifier
                                        .fillMaxSize()
                                        .padding(4.dp),
                                    contentAlignment = Alignment.Center,
                                ) {
                                    Text(
                                        text = label,
                                        style = MaterialTheme.typography.labelSmall,
                                        fontWeight = FontWeight.Bold,
                                        color = fgColor,
                                        textAlign = TextAlign.Center,
                                        maxLines = 2,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        val desc = when (formationId) {
            CropFormationId.GIANT -> stringResource(R.string.crop_hb_form_giant_desc)
            CropFormationId.ALIEN -> stringResource(R.string.crop_hb_form_alien_desc)
            CropFormationId.KING -> stringResource(R.string.crop_hb_form_king_desc)
            CropFormationId.RADIANT -> stringResource(
                R.string.crop_hb_form_radiant_desc_fmt,
                selectedMutant.tagThreshold,
                primaryTag.localizedLabel(languageTag),
            )
        }
        Text(
            text = desc,
            style = MaterialTheme.typography.bodySmall,
            color = scheme.onSurfaceVariant,
        )
    }
}
