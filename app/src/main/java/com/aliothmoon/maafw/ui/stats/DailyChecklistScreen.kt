package com.aliothmoon.maafw.ui.stats

import com.aliothmoon.maafw.ui.components.PetitHelpButton
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Text
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextOverflow
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.stats.DailyTodoBus
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import kotlinx.coroutines.delay

/** 独立每日清单一级/推入式页面路由常量（供协调者统一接线）。 */
object DailyChecklistRoutes {
    const val DAILY_CHECKLIST = "daily_checklist"
}

/**
 * 可独立挂载为一级/二级页面的每日清单工作台（对齐上游 `DailyChecklistPage.tsx`）：
 * - 复用 [DailyChecklistSection]，与统计页共享同一份 [DailyTodoBus] 及真实 10 人友邻状态；
 * - 动态跟随当前配置区服（也可显式传入 [server] 覆盖），每 30 秒自动刷新日切倒计时；
 * - 通过 [onJumpTarget] 将清单条目与空友邻提示无缝导向星海/花卉/烹饪/友邻图鉴等模块。
 */
@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun DailyChecklistScreen(
    onBack: () -> Unit,
    modifier: Modifier = Modifier,
    server: String? = null,
    onJumpTarget: ((String) -> Unit)? = null,
) {
    val todoSnapshot by DailyTodoBus.state.collectAsStateWithLifecycle()
    var nowMs by remember { mutableLongStateOf(System.currentTimeMillis()) }
    var customizeOpen by rememberSaveable { mutableStateOf(false) }

    LaunchedEffect(Unit) {
        while (true) {
            nowMs = System.currentTimeMillis()
            DailyTodoBus.refreshClock()
            delay(30_000L)
        }
    }

    Scaffold(
        modifier = modifier.fillMaxSize(),
        containerColor = MaterialTheme.colorScheme.background,
        topBar = {
            TopAppBar(
                title = {
                    Text(
                        text = stringResource(R.string.daily_checklist_title),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                },
                navigationIcon = {
                    IconButton(onClick = onBack) {
                        Icon(
                            imageVector = Icons.AutoMirrored.Filled.ArrowBack,
                            contentDescription = stringResource(R.string.daily_checklist_done),
                        )
                    }
                },
                actions = {
                    PetitHelpButton(workbenchId = "daily_checklist")
                },
            )
        },
    ) { innerPadding ->
        val horizontalPad = MaaTheme.style.layout.pageHorizontalPadding
        LazyColumn(
            modifier = Modifier
                .fillMaxSize()
                .padding(innerPadding),
            contentPadding = PaddingValues(
                start = horizontalPad,
                end = horizontalPad,
                top = MaaDesignTokens.Spacing.xs,
                bottom = MaaDesignTokens.Spacing.xxl,
            ),
            verticalArrangement = Arrangement.spacedBy(MaaDesignTokens.Spacing.sm),
        ) {
            item(key = "checklist_account_bar") {
                AccountSwitcherBar()
            }
            item(key = "checklist_body") {
                DailyChecklistSection(
                    todoSnapshot = todoSnapshot,
                    nowMs = nowMs,
                    server = server,
                    onJumpTarget = onJumpTarget,
                    showNeighborQuickSection = true,
                    customizeOpenExternal = customizeOpen,
                    onCustomizeOpenChange = { customizeOpen = it },
                )
            }
        }
    }
}
