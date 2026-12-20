package com.aliothmoon.maafw.ui.stats

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyListScope
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.Checkbox
import androidx.compose.material3.FilterChip
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.CustomTodoItem
import com.aliothmoon.maafw.stats.DailyTodoBus
import com.aliothmoon.maafw.stats.DailyTodoSnapshot
import com.aliothmoon.maafw.stats.NeighborCatalog
import com.aliothmoon.maafw.stats.NeighborDailyProgress
import com.aliothmoon.maafw.stats.NeighborFilter
import com.aliothmoon.maafw.stats.NeighborHandbookBus
import com.aliothmoon.maafw.stats.NeighborProfile
import com.aliothmoon.maafw.stats.SettledNeighborsSnapshot
import com.aliothmoon.maafw.stats.TodoCadence
import com.aliothmoon.maafw.ui.components.MaaCard
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.theme.MaaDesignTokens
import java.util.Locale

/** #422 每日待办与邻里入住标记 LazyColumn 面板。 */
@OptIn(ExperimentalLayoutApi::class)
internal fun LazyListScope.dailyTodoSection(
    todoSnapshot: DailyTodoSnapshot,
    neighborsSnapshot: SettledNeighborsSnapshot,
    neighborFilter: NeighborFilter,
    draftTitle: String,
    nowMs: Long,
    onNeighborFilterChange: (NeighborFilter) -> Unit,
    onDraftTitleChange: (String) -> Unit,
) {
    val dailyCountdown = formatResetCountdown(todoSnapshot.dailyCountdownMillis(nowMs))
    val weeklyCountdown = formatResetCountdown(todoSnapshot.weeklyCountdownMillis(nowMs))

    item(key = "todo_header") {
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.SpaceBetween,
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Column {
                        Text(
                            text = "${todoSnapshot.completedCheckboxes} / ${todoSnapshot.totalCheckboxes}",
                            style = MaterialTheme.typography.titleLarge.copy(fontFeatureSettings = "tnum"),
                            fontWeight = FontWeight.Bold,
                        )
                        Text(
                            text = "${stringResource(R.string.daily_todo_reset_daily_fmt, dailyCountdown)} · ${
                                stringResource(R.string.daily_todo_reset_weekly_fmt, weeklyCountdown)
                            }",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                        MaaOutlinedButton(onClick = { DailyTodoBus.completeAllToday() }) {
                            Text(stringResource(R.string.daily_todo_complete_all))
                        }
                        MaaOutlinedButton(onClick = { DailyTodoBus.resetToday() }) {
                            Text(stringResource(R.string.daily_todo_reset_today))
                        }
                    }
                }
            }
        }
    }

    item(key = "todo_neighbors_header") {
        Text(
            text = stringResource(R.string.daily_todo_neighbors_title),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
        )
    }

    if (todoSnapshot.neighborProgress.isEmpty()) {
        item(key = "todo_neighbors_empty") {
            MaaCard(modifier = Modifier.fillMaxWidth()) {
                Text(
                    text = stringResource(R.string.daily_todo_neighbors_empty),
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                )
            }
        }
    } else {
        items(items = todoSnapshot.neighborProgress, key = { "todo_nb_${it.neighborId}" }) { progress ->
            NeighborTodoRow(progress)
        }
    }

    item(key = "todo_daily_header") {
        Text(
            text = stringResource(R.string.daily_todo_daily_section),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
        )
    }
    items(items = todoSnapshot.dailyItems, key = { "todo_item_${it.id}" }) { item ->
        CustomTodoRow(item)
    }

    item(key = "todo_weekly_header") {
        Text(
            text = stringResource(R.string.daily_todo_weekly_section),
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier.padding(top = MaaDesignTokens.Spacing.xs),
        )
    }
    items(items = todoSnapshot.weeklyItems, key = { "todo_item_${it.id}" }) { item ->
        CustomTodoRow(item)
    }

    item(key = "todo_add_form") {
        MaaCard(modifier = Modifier.fillMaxWidth()) {
            Column(
                modifier = Modifier.padding(MaaDesignTokens.Spacing.md),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
            ) {
                OutlinedTextField(
                    value = draftTitle,
                    onValueChange = onDraftTitleChange,
                    placeholder = { Text(stringResource(R.string.daily_todo_add_hint)) },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm)) {
                    MaaOutlinedButton(
                        enabled = draftTitle.isNotBlank(),
                        onClick = {
                            if (DailyTodoBus.addCustomItem(draftTitle, TodoCadence.DAILY)) {
                                onDraftTitleChange("")
                            }
                        },
                    ) {
                        Text(stringResource(R.string.daily_todo_add_daily))
                    }
                    MaaOutlinedButton(
                        enabled = draftTitle.isNotBlank(),
                        onClick = {
                            if (DailyTodoBus.addCustomItem(draftTitle, TodoCadence.WEEKLY)) {
                                onDraftTitleChange("")
                            }
                        },
                    ) {
                        Text(stringResource(R.string.daily_todo_add_weekly))
                    }
                }
            }
        }
    }

    item(key = "neighbor_handbook_header") {
        Column(verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
            Text(
                text = stringResource(R.string.neighbor_handbook_title),
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
                modifier = Modifier.padding(top = MaaDesignTokens.Spacing.sm),
            )
            FlowRow(
                horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
                verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
            ) {
                FilterChip(
                    selected = neighborFilter == NeighborFilter.ALL,
                    onClick = { onNeighborFilterChange(NeighborFilter.ALL) },
                    label = { Text(stringResource(R.string.neighbor_filter_all)) },
                )
                FilterChip(
                    selected = neighborFilter == NeighborFilter.SETTLED,
                    onClick = { onNeighborFilterChange(NeighborFilter.SETTLED) },
                    label = { Text(stringResource(R.string.neighbor_filter_settled)) },
                )
                FilterChip(
                    selected = neighborFilter == NeighborFilter.MET,
                    onClick = { onNeighborFilterChange(NeighborFilter.MET) },
                    label = { Text(stringResource(R.string.neighbor_filter_met)) },
                )
                FilterChip(
                    selected = neighborFilter == NeighborFilter.UNMET,
                    onClick = { onNeighborFilterChange(NeighborFilter.UNMET) },
                    label = { Text(stringResource(R.string.neighbor_filter_unmet)) },
                )
            }
        }
    }

    val filteredNeighbors = neighborsSnapshot.filter(neighborFilter)
    items(items = filteredNeighbors, key = { "nb_handbook_${it.id}" }) { profile ->
        NeighborHandbookRow(
            profile = profile,
            isMet = profile.id in neighborsSnapshot.metIds,
            isSettled = profile.id in neighborsSnapshot.settledIds,
        )
    }
}

@Composable
private fun NeighborTodoRow(progress: NeighborDailyProgress) {
    val profile = NeighborCatalog.byId[progress.neighborId]
    val displayName = profile?.let { localizedNeighborName(it) } ?: progress.neighborId
    val gifts = profile?.preferredGifts.orEmpty().joinToString(" / ")

    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = displayName,
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
                if (gifts.isNotEmpty()) {
                    Text(
                        text = stringResource(R.string.daily_todo_gifts_hint, gifts),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                Checkbox(
                    checked = progress.talked,
                    onCheckedChange = { DailyTodoBus.toggleNeighborTalked(progress.neighborId) },
                )
                Text(stringResource(R.string.daily_todo_talked), style = MaterialTheme.typography.labelMedium)
                Checkbox(
                    checked = progress.gifted,
                    onCheckedChange = { DailyTodoBus.toggleNeighborGifted(progress.neighborId) },
                )
                Text(stringResource(R.string.daily_todo_gifted), style = MaterialTheme.typography.labelMedium)
            }
        }
    }
}

@Composable
private fun CustomTodoRow(item: CustomTodoItem) {
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.sm, vertical = MaaDesignTokens.Spacing.xs),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.weight(1f),
            ) {
                Checkbox(
                    checked = item.completed,
                    onCheckedChange = { DailyTodoBus.toggleTodoItem(item.id) },
                )
                Text(
                    text = localizedTodoTitle(item),
                    style = MaterialTheme.typography.bodyMedium,
                    textDecoration = if (item.completed) TextDecoration.LineThrough else TextDecoration.None,
                    color = if (item.completed) {
                        MaterialTheme.colorScheme.onSurfaceVariant
                    } else {
                        MaterialTheme.colorScheme.onSurface
                    },
                )
            }
            if (!item.isDefaultTemplate) {
                TextButton(onClick = { DailyTodoBus.deleteItem(item.id) }) {
                    Text(stringResource(R.string.daily_todo_delete))
                }
            }
        }
    }
}

@Composable
private fun NeighborHandbookRow(
    profile: NeighborProfile,
    isMet: Boolean,
    isSettled: Boolean,
) {
    MaaCard(modifier = Modifier.fillMaxWidth()) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = MaaDesignTokens.Spacing.md, vertical = MaaDesignTokens.Spacing.sm),
            horizontalArrangement = Arrangement.SpaceBetween,
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = localizedNeighborName(profile),
                    style = MaterialTheme.typography.bodyLarge,
                    fontWeight = FontWeight.Medium,
                )
                if (profile.preferredGifts.isNotEmpty()) {
                    Text(
                        text = stringResource(R.string.daily_todo_gifts_hint, profile.preferredGifts.joinToString(" / ")),
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
            Row(horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs)) {
                FilterChip(
                    selected = isMet,
                    onClick = { NeighborHandbookBus.setMet(profile.id, !isMet) },
                    label = { Text(stringResource(R.string.neighbor_badge_met)) },
                )
                FilterChip(
                    selected = isSettled,
                    onClick = { NeighborHandbookBus.setSettled(profile.id, !isSettled) },
                    label = { Text(stringResource(R.string.neighbor_badge_settled)) },
                )
            }
        }
    }
}

@Composable
private fun localizedTodoTitle(item: CustomTodoItem): String {
    return when (item.id) {
        "tpl_daily_mail" -> stringResource(R.string.daily_todo_tpl_mail)
        "tpl_daily_footprints" -> stringResource(R.string.daily_todo_tpl_footprints)
        "tpl_daily_glenn_sell" -> stringResource(R.string.daily_todo_tpl_glenn_sell)
        "tpl_weekly_bazaar" -> stringResource(R.string.daily_todo_tpl_weekly_bazaar)
        else -> item.title
    }
}

@Composable
private fun localizedNeighborName(profile: NeighborProfile): String {
    val locales = LocalConfiguration.current.locales
    val locale = if (!locales.isEmpty) locales.get(0) else Locale.getDefault()
    return when {
        locale.language.equals("en", ignoreCase = true) -> profile.nameEn
        locale.country.equals("TW", ignoreCase = true) || locale.country.equals("HK", ignoreCase = true) -> profile.nameTw
        else -> profile.nameZh
    }
}

private fun formatResetCountdown(millis: Long): String {
    val totalMinutes = (millis / 60_000L).coerceAtLeast(0L)
    val days = totalMinutes / (60L * 24L)
    val hours = (totalMinutes % (60L * 24L)) / 60L
    val mins = totalMinutes % 60L
    return if (days > 0L) {
        "${days}d ${hours}h"
    } else {
        "${hours}h ${mins}m"
    }
}
