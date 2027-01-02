package com.aliothmoon.maafw.ui.settings.search

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.tween
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Search
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.compositionLocalOf
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.settings.search.SearchResultCategory
import com.aliothmoon.maafw.settings.search.SearchableSetting
import com.aliothmoon.maafw.settings.search.SettingLocation
import com.aliothmoon.maafw.settings.search.SettingSearchEntry
import com.aliothmoon.maafw.settings.search.SettingSearchIndexCache
import com.aliothmoon.maafw.settings.search.SettingSearchMatcher
import com.aliothmoon.maafw.settings.search.SettingSearchNavigator
import com.aliothmoon.maafw.settings.search.SettingSearchRequest
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.ITextField
import com.aliothmoon.maafw.ui.components.MaaCardSurface
import com.aliothmoon.maafw.ui.components.MaaExpandChevron
import com.aliothmoon.maafw.ui.components.MaaNavigationRow
import kotlinx.coroutines.delay

private val LocalSettingSearchRequest = compositionLocalOf<SettingSearchRequest?> { null }
private val LocalSettingSearchNavigator = staticCompositionLocalOf<SettingSearchNavigator?> { null }

/**
 * 在 AppRoot 订阅一次，经 CompositionLocal 下发给各个锚点
 *
 * 不让每个锚点各自 collect：设置页一屏几十个锚点，各起一个收集器会掉帧。
 * compositionLocalOf（非 static）只让真正读它的锚点重组
 */
@Composable
fun ProvideSettingSearch(navigator: SettingSearchNavigator, content: @Composable () -> Unit) {
    val request by navigator.pending.collectAsStateWithLifecycle()
    CompositionLocalProvider(
        LocalSettingSearchNavigator provides navigator,
        LocalSettingSearchRequest provides request,
        content = content,
    )
}

/** 当前请求要不要这个分区展开；可折叠卡把它当 revealToken 传给 MaaCard */
@Composable
fun sectionRevealToken(sectionKey: String): Any? =
    LocalSettingSearchRequest.current?.takeIf { request ->
        val location = request.entry.location
        location is SettingLocation.Section && location.sectionKey == sectionKey && request.isFresh()
    }

/** 当前请求落在任一以 [prefix] 开头的子分区时触发外层分组卡展开（如「任务设置」下的所有 PI 分区） */
@Composable
fun sectionPrefixRevealToken(prefix: String): Any? =
    LocalSettingSearchRequest.current?.takeIf { request ->
        val location = request.entry.location
        location is SettingLocation.Section && location.sectionKey.startsWith(prefix) && request.isFresh()
    }

/** 同 [sectionRevealToken]，给整张卡自己就是锚点的可折叠卡（首页的资源、控制器） */
@Composable
fun anchorRevealToken(anchor: String): Any? =
    LocalSettingSearchRequest.current?.takeIf { it.entry.anchor == anchor && it.isFresh() }

/** 当前请求落在哪个位置；任务页用它决定要不要把快捷面板打开 */
@Composable
fun pendingSearchLocation(): SettingLocation? =
    LocalSettingSearchRequest.current?.takeIf { it.isFresh() }?.entry?.location

/**
 * 命中时滚进视野并闪两下，闪完消费请求
 *
 * 只包常显内容；锚点在折叠卡里时，卡先被 [sectionRevealToken] 展开，锚点这才进组合
 */
@Composable
fun SettingSearchTarget(
    anchor: String,
    modifier: Modifier = Modifier,
    content: @Composable () -> Unit,
) {
    val request = LocalSettingSearchRequest.current?.takeIf { it.entry.anchor == anchor }
    val fresh = request?.isFresh() == true
    val flash = remember { Animatable(0f) }
    val requester = remember { BringIntoViewRequester() }
    if (request != null) {
        val navigator = LocalSettingSearchNavigator.current
        // 闪完再消费：请求不变，effect 就不会被取消。
        // 闪到一半锚点离开组合（用户把卡收起）也算消费，否则请求还新鲜，锚点再进组合会凭空重放；
        // 锚点不会露面前先离开组合：折叠卡展开后锚点才进来，切过去的页进组合后一直留到落定，任务页面板落定才开
        LaunchedEffect(request) {
            try {
                if (fresh) {
                    // 展开动画要几帧才把锚点量出来；滚一次，等动画走完再补一次，免得只露出标题
                    withFrameNanos { }
                    withFrameNanos { }
                    requester.bringIntoView()
                    delay(EXPAND_SETTLE_MS)
                    requester.bringIntoView()
                    repeat(2) {
                        flash.animateTo(1f, tween(180))
                        flash.animateTo(0f, tween(420))
                    }
                }
            } finally {
                navigator?.consume(request)
            }
        }
    }

    val highlight = MaterialTheme.colorScheme.primary
    Box(
        modifier = modifier
            .bringIntoViewRequester(requester)
            .drawBehind {
                if (flash.value <= 0f) return@drawBehind
                // 往两侧各溢出一点，盖住卡片内边距，看起来是整行亮而不是文字底下一块
                val bleed = HIGHLIGHT_BLEED.toPx()
                drawRect(
                    color = highlight.copy(alpha = 0.18f * flash.value),
                    topLeft = Offset(-bleed, 0f),
                    size = Size(size.width + bleed * 2, size.height),
                )
            },
    ) {
        content()
    }
}

@Composable
fun SettingSearchField(query: String, onQueryChange: (String) -> Unit, modifier: Modifier = Modifier) {
    ITextField(
        value = query,
        onValueChange = onQueryChange,
        modifier = modifier.fillMaxWidth(),
        placeholder = stringResource(R.string.settings_search_hint),
        trailingIcon = {
            if (query.isEmpty()) {
                Icon(
                    imageVector = Icons.Filled.Search,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            } else {
                IconButton(onClick = { onQueryChange("") }) {
                    Icon(
                        imageVector = Icons.Filled.Close,
                        contentDescription = stringResource(R.string.settings_search_clear),
                    )
                }
            }
        },
    )
}

/**
 * 统一搜索结果（`LazyColumn` 虚拟化 + 120ms 防抖 + 五大分类折叠 + 每组默认 Top-5）：
 *
 * [entries] 由调用方汇总：静态设置 + PI 全局/资源/控制器选项 + [SettingSearchIndex.dynamicEntries]。
 * 调用方须将本组件置于外层 `verticalScroll` 之外并传入有限高度（如 `Modifier.weight(1f)`），
 * 避免 Compose 无限高约束异常。
 */
@Composable
fun SettingSearchResults(
    entries: List<SettingSearchEntry>,
    query: String,
    onClick: (SettingSearchEntry) -> Unit,
    modifier: Modifier = Modifier,
) {
    val context = LocalContext.current
    val localeKey = LocalConfiguration.current.locales.toLanguageTags()

    var debouncedQuery by remember { mutableStateOf(query) }
    LaunchedEffect(query) {
        if (query.isBlank()) {
            debouncedQuery = ""
        } else {
            delay(SEARCH_DEBOUNCE_MS)
            debouncedQuery = query
        }
    }

    val searchables = remember(entries, localeKey) {
        SettingSearchIndexCache.getOrBuild(localeKey, entries) {
            entries.map { entry ->
                SearchableSetting(
                    entry = entry,
                    title = entry.title.resolve(context),
                    description = entry.description.resolve(context),
                    keywords = entry.keywords.resolve(context),
                    path = entry.location.path.joinToString(PATH_SEPARATOR) { it.resolve(context) },
                )
            }
        }
    }

    val groupedResults = remember(searchables, debouncedQuery) {
        SettingSearchMatcher.groupByCategory(SettingSearchMatcher.filter(searchables, debouncedQuery))
    }

    // 每次搜索词更新重置折叠与「展开更多」状态，保持每组清爽的 Top-5 视口
    var collapsedCategories by remember(debouncedQuery) { mutableStateOf(emptySet<SearchResultCategory>()) }
    var expandedAllCategories by remember(debouncedQuery) { mutableStateOf(emptySet<SearchResultCategory>()) }

    if (debouncedQuery.isBlank()) {
        return
    }

    if (groupedResults.isEmpty()) {
        Box(
            modifier = modifier
                .fillMaxWidth()
                .padding(vertical = MaaDesignTokens.Spacing.lg),
        ) {
            Text(
                text = stringResource(R.string.settings_search_empty),
                style = MaterialTheme.typography.bodyMedium,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        return
    }

    LazyColumn(
        modifier = modifier.fillMaxWidth(),
        contentPadding = PaddingValues(bottom = MaaDesignTokens.Spacing.xxl + 88.dp),
        verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        for (group in groupedResults) {
            val category = group.category
            val isCollapsed = category in collapsedCategories
            val isExpandedAll = category in expandedAllCategories
            val visibleItems = if (isCollapsed) {
                emptyList()
            } else if (isExpandedAll || group.items.size <= DEFAULT_GROUP_LIMIT) {
                group.items
            } else {
                group.items.take(DEFAULT_GROUP_LIMIT)
            }
            val remainingCount = (group.items.size - DEFAULT_GROUP_LIMIT).coerceAtLeast(0)

            item(key = "header:${category.name}") {
                SearchGroupHeader(
                    title = stringResource(categoryTitleRes(category)),
                    count = group.items.size,
                    expanded = !isCollapsed,
                    onToggle = {
                        collapsedCategories = if (isCollapsed) {
                            collapsedCategories - category
                        } else {
                            collapsedCategories + category
                        }
                    },
                )
            }

            itemsIndexed(
                items = visibleItems,
                key = { index, item -> "row:${category.name}:${item.entry.anchor}:$index" },
            ) { _, item ->
                SearchResultRowCard(
                    item = item,
                    onClick = { onClick(item.entry) },
                )
            }

            if (!isCollapsed && remainingCount > 0) {
                item(key = "more:${category.name}") {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.End,
                    ) {
                        TextButton(
                            onClick = {
                                expandedAllCategories = if (isExpandedAll) {
                                    expandedAllCategories - category
                                } else {
                                    expandedAllCategories + category
                                }
                            },
                        ) {
                            Text(
                                text = if (isExpandedAll) {
                                    stringResource(R.string.search_group_show_less)
                                } else {
                                    stringResource(R.string.search_group_show_more, remainingCount)
                                },
                                style = MaterialTheme.typography.labelMedium,
                            )
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun SearchGroupHeader(
    title: String,
    count: Int,
    expanded: Boolean,
    onToggle: () -> Unit,
) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onToggle)
            .padding(
                top = MaaDesignTokens.Spacing.sm,
                bottom = MaaDesignTokens.Spacing.xxs,
                start = MaaDesignTokens.Spacing.xs,
                end = MaaDesignTokens.Spacing.xs,
            ),
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.xs),
    ) {
        Text(
            text = title,
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.weight(1f),
        )
        Surface(
            color = MaterialTheme.colorScheme.secondaryContainer,
            shape = RoundedCornerShape(MaaTheme.style.radii.inner),
        ) {
            Text(
                text = count.toString(),
                style = MaterialTheme.typography.labelSmall,
                color = MaterialTheme.colorScheme.onSecondaryContainer,
                modifier = Modifier.padding(horizontal = MaaDesignTokens.Spacing.xs, vertical = 2.dp),
            )
        }
        MaaExpandChevron(expanded = expanded)
    }
}

@Composable
private fun SearchResultRowCard(
    item: SearchableSetting,
    onClick: () -> Unit,
) {
    val subtitle = remember(item.path, item.description) {
        val descSnippet = item.description.lineSequence().firstOrNull { it.isNotBlank() }?.trim().orEmpty()
        when {
            item.path.isNotBlank() && descSnippet.isNotBlank() -> "${item.path} · $descSnippet"
            item.path.isNotBlank() -> item.path
            else -> descSnippet.ifBlank { null }
        }
    }
    MaaCardSurface(modifier = Modifier.fillMaxWidth()) {
        Column(
            modifier = Modifier.padding(
                horizontal = MaaTheme.style.cardPaddingHorizontal,
                vertical = MaaDesignTokens.Spacing.xxs,
            ),
        ) {
            MaaNavigationRow(
                label = item.title,
                description = subtitle?.take(MAX_SUBTITLE_CHARS),
                onClick = onClick,
            )
        }
    }
}

private fun categoryTitleRes(category: SearchResultCategory): Int = when (category) {
    SearchResultCategory.SETTINGS -> R.string.search_category_settings
    SearchResultCategory.TASKS -> R.string.search_category_tasks
    SearchResultCategory.TASK_OPTIONS -> R.string.search_category_task_options
    SearchResultCategory.ERROR_CODES -> R.string.search_category_error_codes
    SearchResultCategory.WORKBENCH_GUIDES -> R.string.search_category_workbench_guides
}

private const val PATH_SEPARATOR = " › "
private const val EXPAND_SETTLE_MS = 280L
private const val SEARCH_DEBOUNCE_MS = 120L
private const val DEFAULT_GROUP_LIMIT = 5
private const val MAX_SUBTITLE_CHARS = 120
private val HIGHLIGHT_BLEED = 8.dp
