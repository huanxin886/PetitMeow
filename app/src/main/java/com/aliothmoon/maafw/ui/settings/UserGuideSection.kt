package com.aliothmoon.maafw.ui.settings

import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.outlined.HelpOutline
import androidx.compose.material.icons.automirrored.outlined.ScreenShare
import androidx.compose.material.icons.outlined.AutoAwesome
import androidx.compose.material.icons.outlined.Explore
import androidx.compose.material.icons.outlined.PhonelinkSetup
import androidx.compose.material.icons.outlined.PlayCircleOutline
import androidx.compose.material.icons.outlined.Tune
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.settings.search.SettingAnchors
import com.aliothmoon.maafw.settings.search.SettingsSections
import com.aliothmoon.maafw.theme.MaaDesignTokens
import com.aliothmoon.maafw.ui.components.MaaExpandableSettingRow
import com.aliothmoon.maafw.ui.components.MaaMarkdown
import com.aliothmoon.maafw.ui.components.MaaSettingNavRow
import com.aliothmoon.maafw.ui.components.MaaSettingsSection
import com.aliothmoon.maafw.ui.settings.search.SettingSearchTarget
import com.aliothmoon.maafw.ui.settings.search.sectionRevealToken

private data class GuideChapter(
    @param:StringRes val titleRes: Int,
    @param:StringRes val descRes: Int,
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

1. **授权权限后端**：在「首页」检查权限状态，推荐优先使用 **Shizuku** 或 **Root**（支持后台虚拟屏挂机，不占用手机主屏）；若未激活 Shizuku，也可切换至 **无障碍前台模式**。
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
 * 设置页顶部默认折叠的「使用文档&引导」分区：
 * - 第一项为「新手引导（画框分步教学）」入口，点击后启动跨页面聚光灯引导；
 * - 下方 6 篇内置 Markdown 指南全部支持页内小卡片展开阅读，不使用底部弹窗。
 */
@Composable
internal fun UserGuideSection(
    onStartGuidedTour: () -> Unit,
) {
    var expandedChapterIndex by rememberSaveable { mutableIntStateOf(-1) }

    MaaSettingsSection(
        title = stringResource(R.string.settings_section_user_guide),
        revealToken = sectionRevealToken(SettingsSections.USER_GUIDE),
        initialExpanded = false,
    ) {
        SettingSearchTarget(SettingAnchors.USER_GUIDE) {
            MaaSettingNavRow(
                title = stringResource(R.string.setup_guide_button_title),
                icon = Icons.Outlined.Explore,
                description = stringResource(R.string.setup_guide_button_desc),
                onClick = onStartGuidedTour,
            )
        }
        BuiltinGuideChapters.forEachIndexed { index, chapter ->
            val isExpanded = expandedChapterIndex == index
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
    }
}
