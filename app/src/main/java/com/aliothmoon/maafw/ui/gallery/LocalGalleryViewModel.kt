package com.aliothmoon.maafw.ui.gallery

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.aliothmoon.maafw.gallery.GalleryCategory
import com.aliothmoon.maafw.gallery.GalleryFilterState
import com.aliothmoon.maafw.gallery.GalleryScanSummary
import com.aliothmoon.maafw.gallery.GallerySortMode
import com.aliothmoon.maafw.gallery.GalleryTimeFilter
import com.aliothmoon.maafw.gallery.LocalScreenshotGalleryRepository
import com.aliothmoon.maafw.gallery.LocalScreenshotItem
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

data class LocalGalleryUiState(
    val isLoading: Boolean = false,
    val allItems: List<LocalScreenshotItem> = emptyList(),
    val filteredItems: List<LocalScreenshotItem> = emptyList(),
    val summary: GalleryScanSummary = GalleryScanSummary(),
    val filter: GalleryFilterState = GalleryFilterState(),
    val previewItem: LocalScreenshotItem? = null,
    val lastErrorMessage: String? = null,
)

/**
 * 本地焕彩 / 奇迹盛宴截图相册 ViewModel。
 */
class LocalGalleryViewModel(
    private val repository: LocalScreenshotGalleryRepository,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
    private val clock: () -> Long = System::currentTimeMillis,
    autoScan: Boolean = true,
) : ViewModel() {

    private val _uiState = MutableStateFlow(LocalGalleryUiState())
    val uiState: StateFlow<LocalGalleryUiState> = _uiState.asStateFlow()

    init {
        if (autoScan) {
            refresh()
        }
    }

    /** 同步扫描方法（供纯 JVM 单测及后台刷新统一复用）。 */
    fun refreshSync() {
        val items = repository.scanAll()
        val nowMs = clock()
        _uiState.update { prev ->
            val filtered = repository.filterItems(items, prev.filter, nowMs)
            val preview = prev.previewItem?.let { current ->
                items.firstOrNull { it.canonicalPath == current.canonicalPath }
            }
            prev.copy(
                isLoading = false,
                allItems = items,
                filteredItems = filtered,
                summary = repository.buildSummary(items),
                previewItem = preview,
                lastErrorMessage = null,
            )
        }
    }

    fun refresh() {
        _uiState.update { it.copy(isLoading = true, lastErrorMessage = null) }
        viewModelScope.launch {
            val items = withContext(ioDispatcher) { repository.scanAll() }
            val nowMs = clock()
            _uiState.update { prev ->
                val filtered = repository.filterItems(items, prev.filter, nowMs)
                val preview = prev.previewItem?.let { current ->
                    items.firstOrNull { it.canonicalPath == current.canonicalPath }
                }
                prev.copy(
                    isLoading = false,
                    allItems = items,
                    filteredItems = filtered,
                    summary = repository.buildSummary(items),
                    previewItem = preview,
                )
            }
        }
    }

    fun selectCategory(category: GalleryCategory?) {
        updateFilter { prev ->
            prev.copy(category = if (prev.category == category) null else category)
        }
    }

    fun selectModeTag(modeTag: String?) {
        updateFilter { prev ->
            prev.copy(modeTag = if (prev.modeTag == modeTag) null else modeTag)
        }
    }

    fun selectTimeFilter(timeFilter: GalleryTimeFilter) {
        updateFilter { it.copy(timeFilter = timeFilter, dayKeyFilter = null) }
    }

    fun selectDayKey(dayKey: String?) {
        updateFilter { prev ->
            prev.copy(
                dayKeyFilter = if (prev.dayKeyFilter == dayKey) null else dayKey,
                timeFilter = GalleryTimeFilter.ALL,
            )
        }
    }

    fun updateQuery(query: String) {
        updateFilter { it.copy(query = query) }
    }

    fun selectSortMode(sortMode: GallerySortMode) {
        updateFilter { it.copy(sortMode = sortMode) }
    }

    fun clearFilters() {
        updateFilter { GalleryFilterState() }
    }

    fun openPreview(item: LocalScreenshotItem) {
        _uiState.update { it.copy(previewItem = item) }
    }

    fun closePreview() {
        _uiState.update { it.copy(previewItem = null) }
    }

    fun deleteItemSync(item: LocalScreenshotItem): Result<Unit> {
        val result = repository.deleteSafely(item.file)
        if (result.isSuccess) {
            val remaining = _uiState.value.allItems.filterNot { it.canonicalPath == item.canonicalPath }
            val nowMs = clock()
            _uiState.update { prev ->
                prev.copy(
                    allItems = remaining,
                    filteredItems = repository.filterItems(remaining, prev.filter, nowMs),
                    summary = repository.buildSummary(remaining),
                    previewItem = if (prev.previewItem?.canonicalPath == item.canonicalPath) null else prev.previewItem,
                    lastErrorMessage = null,
                )
            }
        } else {
            _uiState.update { it.copy(lastErrorMessage = result.exceptionOrNull()?.message) }
        }
        return result
    }

    fun deleteItem(item: LocalScreenshotItem, onResult: (Boolean) -> Unit = {}) {
        viewModelScope.launch {
            val result = withContext(ioDispatcher) { repository.deleteSafely(item.file) }
            if (result.isSuccess) {
                val remaining = _uiState.value.allItems.filterNot { it.canonicalPath == item.canonicalPath }
                val nowMs = clock()
                _uiState.update { prev ->
                    prev.copy(
                        allItems = remaining,
                        filteredItems = repository.filterItems(remaining, prev.filter, nowMs),
                        summary = repository.buildSummary(remaining),
                        previewItem = if (prev.previewItem?.canonicalPath == item.canonicalPath) null else prev.previewItem,
                        lastErrorMessage = null,
                    )
                }
                onResult(true)
            } else {
                _uiState.update { it.copy(lastErrorMessage = result.exceptionOrNull()?.message) }
                onResult(false)
            }
        }
    }

    fun validateShareableFile(item: LocalScreenshotItem): Result<File> =
        repository.validateShareableFile(item.file)

    private fun updateFilter(transform: (GalleryFilterState) -> GalleryFilterState) {
        val nowMs = clock()
        _uiState.update { prev ->
            val nextFilter = transform(prev.filter)
            prev.copy(
                filter = nextFilter,
                filteredItems = repository.filterItems(prev.allItems, nextFilter, nowMs),
            )
        }
    }
}
