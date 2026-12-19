package com.aliothmoon.maafw.ui.settings

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.HelpOutline
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.CheckCircle
import androidx.compose.material.icons.outlined.Close
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.PhonelinkSetup
import androidx.compose.material.icons.outlined.PlayCircleOutline
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.labelRes
import com.aliothmoon.maafw.runner.ResolutionPresets
import com.aliothmoon.maafw.session.SessionIntent
import com.aliothmoon.maafw.session.SessionUiState
import com.aliothmoon.maafw.settings.SettingsIntent
import com.aliothmoon.maafw.settings.SettingsUiState
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.theme.MaaTheme
import com.aliothmoon.maafw.ui.components.MaaButton
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaMarkdown
import com.aliothmoon.maafw.ui.components.MaaOutlinedButton
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.components.MaaSingleChoiceFlow
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken

private data class GuideChapter(
    @StringRes val titleRes: Int,
    @StringRes val descRes: Int,
    val icon: ImageVector,
    val body: String,
)

private val BuiltinGuideChapters = listOf(
    GuideChapter(
        titleRes = R.string.user_guide_ch1_title,
        descRes = R.string.user_guide_ch1_desc,
        icon = Icons.Outlined.PlayCircleOutline,
        body = """
**首次运行只需 3 步：**

1. **授权权限后端**：在「首页」或上方「引导设置」选择并授权权限后端。推荐优先使用 **Shizuku** 或 **Root**（支持后台虚拟屏挂机，不占用手机主屏）；若未激活 Shizuku，也可切换至 **无障碍前台模式**。
2. **勾选要跑的任务**：切到「任务」页，可以直接套用顶部 **一键预设**（如日常清体力、海岸巡逻钓鱼、定时赶海），或手动勾选所需任务并展开调整参数。
3. **启动与查看进度**：点击右下角 **开始** 即可运行。后台模式下，任务页上方会实时显示虚拟屏预览与运行日志；随时可按 **音量下键** 一键急停。

> **免校准提示**：内置 720P / 1080P 双套无损模板与安全区自适应锚点，绝大多数机型开箱即用，无需手动校准。
        """.trimIndent(),
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch2_title,
        descRes = R.string.user_guide_ch2_desc,
        icon = Icons.Outlined.PhonelinkSetup,
        body = """
**三种权限后端对比：**
- **Shizuku（推荐）**：无需 Root，通过无线调试激活即可开启后台虚拟屏，手机可正常切回微信、刷视频或熄屏挂机。
- **Root**：已 Root 设备开箱即用，支持后台虚拟屏；云手机若出现触控无效，可在「运行与权限」中开启 **云手机 Root 保权触控**。
- **无障碍前台模式**：无需 Shizuku / Root，通过悬浮球在主屏直接执行，需要授予无障碍与录屏权限。

**后台分辨率与防降帧：**
- **后台分辨率**：默认 `1280×720`（720P）兼顾识别精度与发热；高配设备可切至 `1920×1080` 并配合高清资源包获得更清晰的预览画面。
- **虚拟屏防降帧焦点增强**：部分 ColorOS / HyperOS 机型后台可能锁 15 FPS，开启后可尝试维持更高帧率（停机自动归还主屏焦点）。
        """.trimIndent(),
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch3_title,
        descRes = R.string.user_guide_ch3_desc,
        icon = Icons.Outlined.AutoAwesome,
        body = """
- **日常领取**：一键串联飞件箱、活动签到、络米足迹、万象收藏、星空街市与友邻对话，建议放在队列最前。
- **钓鱼系列（定点 / 鱼塘 / 海岸与河流巡逻 / 街市绕桥）**：
  - 海岸巡逻内置本地视觉分割与鱼影检测模型，自动寻岸、抛竿、提竿与收鱼。
  - **提速建议**：在钓鱼任务参数中，**可选关闭「疾跑」和关闭「使用地图寻路」**，这样效率会大幅度增加。
  - 在「收获统计」中开启多账号统计后，系统会自动按账号隔离记录钓获、赶海、捕虫与图鉴进度。
- **赶海与捕虫**：定时巡航沙滩与岛屿点位，自动拾取贝类与挥网捕虫。
- **商店采购与礼包码**：支持自定义多商品批量采购，以及从「数据、资源与备份」一键同步公测兑换码。
        """.trimIndent(),
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch4_title,
        descRes = R.string.user_guide_ch4_desc,
        icon = Icons.AutoMirrored.Outlined.ScreenShare,
        body = """
- **直触操作**：后台运行时可直接点击或滑动预览画面手动微调角色位置，任务暂停或空闲时即可当「小窗远程操控」使用。
- **贴边悬浮键盘**：点击预览区快捷按钮可唤出可拖拽贴边的输入键盘，方便在后台虚拟屏内输入礼包码或聊天文字。
- **全屏预览 & 切回主屏**：点预览右上角可放大全屏查看；需要接管手操时，可一键将后台游戏无损迁回主屏。
- **画中画（PiP）与屏保**：在「外观与通知提醒」开启回桌面自动进画中画，或在任务快捷选项中开启运行期自动屏保防误触省电。
        """.trimIndent(),
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch5_title,
        descRes = R.string.user_guide_ch5_desc,
        icon = Icons.Outlined.Tune,
        body = """
- **智能温控守卫**：默认开启（42°C 降频 / 45°C 暂停保护），长时间挂机建议保持开启，防止过热掉帧或损伤电池。
- **本地视觉推理线程与精度**：默认自动按本机 CPU 核数 50% 硬上限分配，避免抢占游戏主线程导致卡顿。
- **实验性设置（默认收起）**：
  - **鱼影暗夜 LUT 预处理**：仅在极暗夜间水面看不清鱼影时按需开启，白天建议保持关闭以防误判。
  - **抛竿倍率缓存**：记录自动学习到的抛竿距离修正倍率；更换分辨率或模型后若抛竿偏近/偏远，可在此一键重置。
  - **预览补帧 / 稳帧**：属于高风险 GPU/驱动特性，默认关闭；仅在确认本机兼容时开启。
        """.trimIndent(),
    ),
    GuideChapter(
        titleRes = R.string.user_guide_ch6_title,
        descRes = R.string.user_guide_ch6_desc,
        icon = Icons.AutoMirrored.Outlined.HelpOutline,
        body = """
**Q1：Shizuku 显示未连接或中途断开怎么办？**
- 请检查系统是否开启了「暂停无线调试」或后台省电限制，给 Shizuku 与本应用开启「无限制」电池白名单并锁定后台。

**Q2：按钮点击偏位或识别不到界面？**
- 确认游戏内画质与 HUD 缩放未做极端改动；如确因特殊屏幕比例导致少量点位偏移，可开启底部「开发者模式 → 实机校准模式」微调对应点位。

**Q3：遇到异常如何反馈？**
- 进入「日志与诊断 → 导出日志」，连同问题描述提交到官方 GitHub Issues（`huanxin886/PetitMeow`）。

**Q4：本软件是否收费？**
- **完全免费开源！** 若您通过任何渠道付费购买，请立即退款并举报倒卖商家。
        """.trimIndent(),
    ),
)

/**
 * 设置页顶部：
 * 1. 「引导设置」快捷入口卡片（MAA 风格分步新手引导向导）；
 * 2. 默认折叠的「使用文档」抽屉（6 篇内置指南全部改为页内小卡片展开阅读，不使用底部弹窗）。
 */
@Composable
internal fun UserGuideSection(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
) {
    var setupGuideVisible by rememberSaveable { mutableStateOf(false) }
    var expandedChapterIndex by rememberSaveable { mutableIntStateOf(-1) }

    // 顶部「引导设置」按钮卡片
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(14.dp),
        color = MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.42f),
        border = BorderStroke(
            width = 1.dp,
            color = MaterialTheme.colorScheme.primary.copy(alpha = 0.35f),
        ),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .clickable { setupGuideVisible = true }
                .padding(horizontal = 14.dp, vertical = 12.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Box(
                modifier = Modifier
                    .size(36.dp)
                    .clip(CircleShape)
                    .background(MaterialTheme.colorScheme.primary),
                contentAlignment = Alignment.Center,
            ) {
                Icon(
                    imageVector = Icons.Outlined.Explore,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.onPrimary,
                    modifier = Modifier.size(20.dp),
                )
            }
            Column(
                modifier = Modifier.weight(1f),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                Text(
                    text = stringResource(R.string.setup_guide_button_title),
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onSurface,
                )
                Text(
                    text = stringResource(R.string.setup_guide_button_desc),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
            }
            Surface(
                shape = RoundedCornerShape(999.dp),
                color = MaterialTheme.colorScheme.primary,
            ) {
                Text(
                    text = stringResource(R.string.setup_guide_button_cta),
                    style = MaterialTheme.typography.labelMedium,
                    fontWeight = FontWeight.SemiBold,
                    color = MaterialTheme.colorScheme.onPrimary,
                    modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
                )
            }
        }
    }

    // 默认折叠的「使用文档」分区：页内小卡片手风琴展开
    MaaSettingsSection(
        title = stringResource(R.string.settings_section_user_guide),
        revealToken = sectionRevealToken(SettingsSections.USER_GUIDE),
        initialExpanded = false,
    ) {
        BuiltinGuideChapters.forEachIndexed { index, chapter ->
            val isExpanded = expandedChapterIndex == index
            val chapterRow: @Composable () -> Unit = {
                MaaExpandableSettingRow(
                    title = stringResource(chapter.titleRes),
                    description = stringResource(chapter.descRes),
                    icon = chapter.icon,
                    expanded = isExpanded,
                    onExpandedChange = { open ->
                        expandedChapterIndex = if (open) index else -1
                    },
                ) {
                    Surface(
                        modifier = Modifier.fillMaxWidth(),
                        shape = RoundedCornerShape(10.dp),
                        color = MaterialTheme.colorScheme.surfaceContainerLowest,
                        border = BorderStroke(
                            width = MaaDesignTokens.Separator.thickness,
                            color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.65f),
                        ),
                    ) {
                        MaaMarkdown(
                            text = chapter.body,
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurface,
                            modifier = Modifier
                                .fillMaxWidth()
                                .padding(horizontal = 12.dp, vertical = 10.dp),
                        )
                    }
                }
            }
            if (index == 0) {
                SettingSearchTarget(SettingAnchors.USER_GUIDE) {
                    chapterRow()
                }
            } else {
                chapterRow()
            }
        }
    }

    if (setupGuideVisible) {
        SetupGuideDialog(
            state = state,
            settingsState = settingsState,
            onIntent = onIntent,
            onSettingsIntent = onSettingsIntent,
            onDismiss = { setupGuideVisible = false },
        )
    }
}

/**
 * MAA 风格分步新手引导设置弹窗（居中卡片，不使用底部弹出 Sheet）：
 * 步骤 1：选择权限后端（Shizuku / Root / 无障碍前台）
 * 步骤 2：后台分辨率与智能温控守卫
 * 步骤 3：任务配置、钓鱼提速建议（可选关闭疾跑与使用地图寻路）与多账号统计
 * 步骤 4：配置总览与免费开源声明
 */
@Composable
private fun SetupGuideDialog(
    state: SessionUiState,
    settingsState: SettingsUiState,
    onIntent: (SessionIntent) -> Unit,
    onSettingsIntent: (SettingsIntent) -> Unit,
    onDismiss: () -> Unit,
) {
    val totalSteps = 4
    var currentStep by rememberSaveable { mutableIntStateOf(0) }
    val locked = state.configurationLocked
    val selectedBackend = settingsState.remoteAccess.configuredBackend

    val stepTabs = listOf(
        stringResource(R.string.setup_guide_s1_tab),
        stringResource(R.string.setup_guide_s2_tab),
        stringResource(R.string.setup_guide_s3_tab),
        stringResource(R.string.setup_guide_s4_tab),
    )

    Dialog(
        onDismissRequest = onDismiss,
        properties = DialogProperties(usePlatformDefaultWidth = false),
    ) {
        Surface(
            modifier = Modifier
                .fillMaxWidth(0.92f)
                .widthIn(max = 520.dp),
            shape = RoundedCornerShape(20.dp),
            color = MaterialTheme.colorScheme.surface,
            border = BorderStroke(
                width = 1.dp,
                color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.7f),
            ),
            tonalElevation = 6.dp,
        ) {
            Column(modifier = Modifier.fillMaxWidth()) {
                // 顶栏
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = 18.dp, end = 8.dp, top = 14.dp, bottom = 10.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Icon(
                        imageVector = Icons.Outlined.Explore,
                        contentDescription = null,
                        tint = MaterialTheme.colorScheme.primary,
                        modifier = Modifier.size(22.dp),
                    )
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            text = stringResource(R.string.setup_guide_dialog_title),
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            text = stringResource(R.string.setup_guide_step_fmt, currentStep + 1, totalSteps),
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    IconButton(onClick = onDismiss) {
                        Icon(
                            imageVector = Icons.Outlined.Close,
                            contentDescription = stringResource(R.string.dialog_cancel),
                        )
                    }
                }

                // 横向步骤胶囊条
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .horizontalScroll(rememberScrollState())
                        .padding(horizontal = 16.dp, vertical = 4.dp),
                    horizontalArrangement = Arrangement.spacedBy(6.dp),
                ) {
                    stepTabs.forEachIndexed { idx, label ->
                        val active = idx == currentStep
                        val done = idx < currentStep
                        Surface(
                            shape = RoundedCornerShape(999.dp),
                            color = when {
                                active -> MaterialTheme.colorScheme.primary
                                done -> MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.75f)
                                else -> MaterialTheme.colorScheme.surfaceContainerLow
                            },
                            border = BorderStroke(
                                width = 1.dp,
                                color = if (active || done) {
                                    MaterialTheme.colorScheme.primary.copy(alpha = 0.45f)
                                } else {
                                    MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f)
                                },
                            ),
                            modifier = Modifier
                                .clip(RoundedCornerShape(999.dp))
                                .clickable { currentStep = idx },
                        ) {
                            Text(
                                text = label,
                                style = MaterialTheme.typography.labelMedium,
                                fontWeight = if (active) FontWeight.SemiBold else FontWeight.Medium,
                                color = when {
                                    active -> MaterialTheme.colorScheme.onPrimary
                                    done -> MaterialTheme.colorScheme.onPrimaryContainer
                                    else -> MaterialTheme.colorScheme.onSurfaceVariant
                                },
                                modifier = Modifier.padding(horizontal = 11.dp, vertical = 5.dp),
                            )
                        }
                    }
                }

                HorizontalDivider(
                    modifier = Modifier.padding(top = 8.dp),
                    color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
                )

                // 步骤内容区
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .heightIn(min = 240.dp, max = 380.dp)
                        .verticalScroll(rememberScrollState())
                        .padding(horizontal = 18.dp, vertical = 14.dp),
                    verticalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    when (currentStep) {
                        0 -> {
                            Text(
                                text = "第一步：选择权限后端",
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Text(
                                text = "推荐使用 Shizuku 或 Root，可在后台虚拟屏静默挂机，不占用手机主屏；无 Shizuku / Root 时可选择无障碍前台模式。",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            val backendOptions = RemoteBackend.entries.map { backend ->
                                backend to stringResource(backend.labelRes)
                            }
                            MaaSingleChoiceFlow(
                                options = backendOptions,
                                selected = selectedBackend,
                                enabled = !locked,
                                onSelect = { onSettingsIntent(SettingsIntent.SetBackend(it)) },
                            )
                            SetupGuideTipBox(
                                text = if (selectedBackend == RemoteBackend.ACCESSIBILITY) {
                                    "当前已选无障碍前台模式：回到「首页」授予无障碍与录屏权限即可开始运行。"
                                } else {
                                    "当前已选后台特权模式：请确保已在系统开启 Shizuku / Root 授权，并给本应用开启「无限制」电池白名单。"
                                },
                            )
                        }

                        1 -> {
                            Text(
                                text = "第二步：配置后台分辨率与温控保护",
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            Text(
                                text = "默认 1280×720（720P）兼顾识别精度与发热，推荐大多数设备保持默认；性能充裕可切换 1920×1080。",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            MaaSingleChoiceFlow(
                                options = ResolutionPresets.available.map { it to it.label },
                                selected = state.resolutionPreset,
                                enabled = !locked,
                                onSelect = { onIntent(SessionIntent.SetResolutionPreset(it)) },
                            )
                            Surface(
                                shape = RoundedCornerShape(12.dp),
                                color = MaterialTheme.colorScheme.surfaceContainerLow,
                                border = BorderStroke(
                                    width = MaaDesignTokens.Separator.thickness,
                                    color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
                                ),
                            ) {
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 12.dp, vertical = 10.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                                ) {
                                    Column(modifier = Modifier.weight(1f)) {
                                        Text(
                                            text = "智能温控守卫（推荐开启）",
                                            style = MaterialTheme.typography.bodyMedium,
                                            fontWeight = FontWeight.Medium,
                                        )
                                        Text(
                                            text = "42°C 自动降频、45°C 暂停保护，防止长时间挂机过热",
                                            style = MaterialTheme.typography.labelSmall,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                                        )
                                    }
                                    Switch(
                                        checked = settingsState.thermalGuardEnabled,
                                        onCheckedChange = {
                                            onSettingsIntent(SettingsIntent.SetThermalGuardEnabled(it))
                                        },
                                    )
                                }
                            }
                        }

                        2 -> {
                            Text(
                                text = "第三步：任务配置与钓鱼提速建议",
                                style = MaterialTheme.typography.titleSmall,
                                fontWeight = FontWeight.SemiBold,
                            )
                            SetupGuideTipBox(
                                text = "钓鱼效率核心建议：在「任务」页展开钓鱼任务参数时，可选关闭「疾跑」和关闭「使用地图寻路」，这样效率会大幅度增加！",
                            )
                            Text(
                                text = "• 首次挂机可直接在「任务」页顶部套用一键预设（日常清体 / 海岸巡逻钓鱼 / 定时赶海）。\n• 运行中随时按「音量下键」可一键急停，后台预览画面支持直触操控。",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                            Surface(
                                shape = RoundedCornerShape(12.dp),
                                color = MaterialTheme.colorScheme.surfaceContainerLow,
                                border = BorderStroke(
                                    width = MaaDesignTokens.Separator.thickness,
                                    color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
                                ),
                            ) {
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(horizontal = 12.dp, vertical = 10.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                                ) {
                                    Column(modifier = Modifier.weight(1f)) {
                                        Text(
                                            text = "启用多账号收获统计",
                                            style = MaterialTheme.typography.bodyMedium,
                                            fontWeight = FontWeight.Medium,
                                        )
                                        Text(
                                            text = "按账号隔离记录钓鱼、赶海、捕虫与图鉴进度",
                                            style = MaterialTheme.typography.labelSmall,
                                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                                        )
                                    }
                                    Switch(
                                        checked = settingsState.multiAccountStatsEnabled,
                                        onCheckedChange = {
                                            onSettingsIntent(SettingsIntent.SetMultiAccountStatsEnabled(it))
                                        },
                                    )
                                }
                            }
                        }

                        else -> {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                Icon(
                                    imageVector = Icons.Outlined.CheckCircle,
                                    contentDescription = null,
                                    tint = MaterialTheme.colorScheme.primary,
                                    modifier = Modifier.size(20.dp),
                                )
                                Text(
                                    text = "第四步：已准备就绪",
                                    style = MaterialTheme.typography.titleSmall,
                                    fontWeight = FontWeight.SemiBold,
                                )
                            }
                            Surface(
                                shape = RoundedCornerShape(12.dp),
                                color = MaterialTheme.colorScheme.surfaceContainerLow,
                                border = BorderStroke(
                                    width = MaaDesignTokens.Separator.thickness,
                                    color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f),
                                ),
                            ) {
                                Column(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .padding(12.dp),
                                    verticalArrangement = Arrangement.spacedBy(6.dp),
                                ) {
                                    Text(
                                        text = "• 权限后端：${stringResource(selectedBackend.labelRes)}",
                                        style = MaterialTheme.typography.bodySmall,
                                    )
                                    Text(
                                        text = "• 后台分辨率：${state.resolutionPreset.label}",
                                        style = MaterialTheme.typography.bodySmall,
                                    )
                                    Text(
                                        text = "• 智能温控守卫：${if (settingsState.thermalGuardEnabled) "已开启" else "已关闭"}",
                                        style = MaterialTheme.typography.bodySmall,
                                    )
                                    Text(
                                        text = "• 多账号收获统计：${if (settingsState.multiAccountStatsEnabled) "已开启" else "已关闭"}",
                                        style = MaterialTheme.typography.bodySmall,
                                    )
                                }
                            }
                            SetupGuideTipBox(
                                text = "星布喵（PetitMeow）完全免费开源！如果您是通过付费购买获得的，请立刻退款并举报倒卖商家。",
                            )
                        }
                    }
                }

                HorizontalDivider(color = MaterialTheme.colorScheme.outlineVariant.copy(alpha = 0.6f))

                // 底部导航按钮
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 16.dp, vertical = 12.dp),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                ) {
                    if (currentStep > 0) {
                        MaaOutlinedButton(onClick = { currentStep -= 1 }) {
                            Text(text = stringResource(R.string.setup_guide_prev))
                        }
                    }
                    Spacer(modifier = Modifier.weight(1f))
                    if (currentStep < totalSteps - 1) {
                        MaaButton(onClick = { currentStep += 1 }) {
                            Text(text = stringResource(R.string.setup_guide_next))
                        }
                    } else {
                        MaaButton(onClick = onDismiss) {
                            Text(text = stringResource(R.string.setup_guide_finish))
                        }
                    }
                }
            }
        }
    }
}

@Composable
private fun SetupGuideTipBox(text: String) {
    Surface(
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        color = MaterialTheme.colorScheme.primaryContainer.copy(alpha = 0.35f),
        border = BorderStroke(
            width = 1.dp,
            color = MaterialTheme.colorScheme.primary.copy(alpha = 0.3f),
        ),
    ) {
        Text(
            text = text,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurface,
            modifier = Modifier.padding(horizontal = 12.dp, vertical = 9.dp),
        )
    }
}
