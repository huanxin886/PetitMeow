package com.aliothmoon.maafw.ui.flower

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.outlined.Check
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.flower.FlowerBoardAndJournal
import com.aliothmoon.maafw.flower.FlowerCatalog
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerDetailEntry
import com.aliothmoon.maafw.flower.FlowerFamilyId

@Composable
internal fun HandbookTabContent(
    selectedFamily: FlowerFamilyId,
    onSelectFamily: (FlowerFamilyId) -> Unit,
    inventory: Map<String, Int>,
    collected: Set<String>,
    details: Map<String, FlowerDetailEntry>,
    onToggleCollected: (FlowerFamilyId, FlowerColorId) -> Unit,
) {
    val groupedTiers = remember(selectedFamily) {
        FlowerCatalog.getFamilyColorTiers(selectedFamily)
            .groupBy { it.second }
            .toSortedMap()
    }
    val stages = remember(selectedFamily, inventory) {
        FlowerBoardAndJournal.unlockStages(FlowerCatalog.getFamilyRecipes(selectedFamily), inventory)
    }

    LazyColumn(
        modifier = Modifier.fillMaxSize(),
        contentPadding = PaddingValues(16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        item {
            SectionCard(title = stringResource(R.string.flower_workbench_select_family)) {
                FlowerFamilySelectorChips(
                    selectedFamily = selectedFamily,
                    onSelectFamily = onSelectFamily,
                    details = details,
                    collected = collected,
                )
            }
        }

        if (stages.isNotEmpty()) {
            item {
                val listSep = stringResource(R.string.flower_workbench_list_sep)
                SectionCard(title = stringResource(R.string.flower_workbench_unlock_path_title_fmt, stages.size)) {
                    stages.forEachIndexed { idx, stageRecipes ->
                        val targetNames = stageRecipes.map { r ->
                            FlowerCatalog.getFlowerZhColorName(r.family, r.result)
                        }.distinct()
                        Text(
                            text = stringResource(
                                R.string.flower_workbench_unlock_stage_fmt,
                                idx + 1,
                                targetNames.joinToString(listSep),
                            ),
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                }
            }
        }

        items(groupedTiers.entries.toList(), key = { it.key }) { (gen, pairs) ->
            SectionCard(
                title = if (gen == 0) {
                    stringResource(R.string.flower_workbench_base_handbook)
                } else {
                    stringResource(R.string.flower_workbench_gen_handbook_fmt, gen)
                },
            ) {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    pairs.forEach { (colorId, _) ->
                        val key = FlowerCatalog.flowerKey(selectedFamily, colorId)
                        val isCollected = key in collected
                        val detail = FlowerCatalog.lookupDetail(details, selectedFamily, colorId)
                        HandbookVariantCard(
                            familyId = selectedFamily,
                            colorId = colorId,
                            detail = detail,
                            details = details,
                            collected = isCollected,
                            onToggleCollected = { onToggleCollected(selectedFamily, colorId) },
                        )
                    }
                }
            }
        }
    }
}

/** 单个花卉图鉴变体卡片：展示 `40.dp` 品质描边花朵徽章、名称与详情，点击即可切换收集状态。 */
@Composable
private fun HandbookVariantCard(
    familyId: FlowerFamilyId,
    colorId: FlowerColorId,
    detail: FlowerDetailEntry?,
    details: Map<String, FlowerDetailEntry>,
    collected: Boolean,
    onToggleCollected: () -> Unit,
) {
    val qualityTier = remember(familyId, colorId, detail, details) {
        resolveFlowerQualityTier(
            familyId = familyId,
            colorId = colorId,
            details = details,
            qualityHint = detail?.quality,
        )
    }
    val cardBorderColor = if (collected) {
        flowerQualityBorderColor(tier = qualityTier, locked = false).copy(alpha = 0.55f)
    } else {
        MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.55f)
    }
    val containerColor = if (collected) {
        MaterialTheme.colorScheme.surface
    } else {
        MaterialTheme.colorScheme.surfaceContainer.copy(alpha = 0.72f)
    }
    val cardShape = RoundedCornerShape(12.dp)

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clip(cardShape)
            .clickable(onClick = onToggleCollected),
        shape = cardShape,
        color = containerColor,
        border = BorderStroke(1.dp, cardBorderColor),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 10.dp, vertical = 9.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            FlowerVariantBadgeIcon(
                familyId = familyId,
                colorId = colorId,
                size = 40.dp,
                locked = !collected,
                quality = detail?.quality,
                details = details,
                contentDescription = detail?.name ?: FlowerCatalog.getFlowerIconName(familyId, colorId),
            )
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = detail?.name ?: FlowerCatalog.getFlowerIconName(familyId, colorId),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = if (collected) FontWeight.SemiBold else FontWeight.Medium,
                    color = if (collected) {
                        MaterialTheme.colorScheme.onSurface
                    } else {
                        MaterialTheme.colorScheme.onSurface.copy(alpha = 0.72f)
                    },
                )
                if (detail != null) {
                    val qualityText = stringResource(R.string.flower_workbench_quality_fmt, detail.quality)
                    val priceSuffix = if (detail.price > 0) {
                        stringResource(R.string.flower_workbench_price_suffix_fmt, detail.price)
                    } else {
                        ""
                    }
                    Text(
                        text = buildString {
                            append(qualityText)
                            append(priceSuffix)
                            if (detail.description.isNotBlank()) {
                                append(" · ")
                                append(detail.description.take(36))
                            }
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
            }
            Box(
                modifier = Modifier
                    .size(28.dp)
                    .clip(CircleShape)
                    .background(
                        if (collected) {
                            MaterialTheme.colorScheme.primaryContainer
                        } else {
                            Color.Transparent
                        },
                    )
                    .border(
                        width = 1.dp,
                        color = if (collected) {
                            MaterialTheme.colorScheme.primary
                        } else {
                            MaterialTheme.colorScheme.outlineVariant
                        },
                        shape = CircleShape,
                    ),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = Icons.Outlined.Check,
                    contentDescription = null,
                    modifier = Modifier.size(16.dp),
                    tint = if (collected) {
                        MaterialTheme.colorScheme.primary
                    } else {
                        MaterialTheme.colorScheme.outlineVariant
                    },
                )
            }
        }
    }
}
