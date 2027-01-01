package com.aliothmoon.maafw.notification.qqbot

import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.addJsonObject
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonArray
import kotlinx.serialization.json.putJsonObject

/**
 * QQ 官方 Bot API v2 Inline Keyboard 快捷按钮载荷构造器。
 *
 * 严格遵守 QQ 开放平台规范：
 * - 单张键盘最多 5 行、每行最多 5 个按钮；
 * - 按钮统一采用 `action.type = 2`（指令型快捷触发，`enter = true`），
 *   点击后自动向私聊发送对应指令文本，天然复用 `QqBotCommandHandler` 的常量时间鉴权与去重链路；
 * - 当账号未开通自定义按钮权限时，由 [QqBotApiClient] 自动递增 `msg_seq` 阶梯降级，无感剥离键盘。
 */
object QqBotKeyboardBuilder {

    const val MAX_ROWS: Int = 5
    const val MAX_BUTTONS_PER_ROW: Int = 5
    const val MENU_MAX_PROFILE_BUTTONS: Int = 3

    private const val STYLE_GREY_OUTLINE: Int = 0
    private const val STYLE_BLUE_PRIMARY: Int = 1
    private const val ACTION_TYPE_COMMAND: Int = 2
    private const val PERMISSION_EVERYONE: Int = 2

    data class ButtonSpec(
        val id: String,
        val label: String,
        val commandData: String,
        val primary: Boolean = false,
    )

    /**
     * `/菜单` 快捷交互键盘（PR #1761：≤ 4 行，满足 QQ 最多 5 行硬限）：
     * - 第 1 行：前 3 个配置方案快捷启动（`/start N`）；
     * - 第 2 行：前 3 个配置方案逐一编号停止（`/stop N`，不提供无编号裸停止按钮防误停）；
     * - 第 3 行：`状态` | `菜单`；
     * - 第 4 行：`钓鱼进度` | `钓鱼小结`。
     */
    fun buildMenuKeyboard(
        profiles: List<QqBotProfileItem>,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): JsonObject {
        val rows = mutableListOf<List<ButtonSpec>>()
        val visible = profiles.take(MENU_MAX_PROFILE_BUTTONS)
        if (visible.isNotEmpty()) {
            rows += visible.map { item ->
                ButtonSpec(
                    id = "menu_start_${item.oneBasedIndex}",
                    label = labels.formatBtnStart(item.oneBasedIndex),
                    commandData = "${labels.cmdDataStartPrefix} ${item.oneBasedIndex}",
                    primary = !item.isRunning,
                )
            }
            rows += visible.map { item ->
                ButtonSpec(
                    id = "menu_stop_${item.oneBasedIndex}",
                    label = labels.formatBtnStop(item.oneBasedIndex),
                    commandData = "${labels.cmdDataStop} ${item.oneBasedIndex}",
                    primary = false,
                )
            }
        }
        rows += listOf(
            ButtonSpec(
                id = "menu_status",
                label = labels.btnStatus,
                commandData = labels.cmdDataStatus,
                primary = true,
            ),
            ButtonSpec(
                id = "menu_refresh",
                label = labels.btnMenu,
                commandData = labels.cmdDataMenu,
                primary = false,
            ),
        )
        rows += listOf(
            ButtonSpec(
                id = "menu_fishing_progress",
                label = labels.btnFishingProgress,
                commandData = labels.cmdDataFishingProgress,
                primary = false,
            ),
            ButtonSpec(
                id = "menu_fishing_summary",
                label = labels.btnFishingSummary,
                commandData = labels.cmdDataFishingSummary,
                primary = false,
            ),
        )
        return buildKeyboardJson(rows)
    }

    /** 实时状态/渔获/启停回执卡片底部的单行快捷操作栏。 */
    fun buildQuickActionsKeyboard(
        isRunning: Boolean,
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): JsonObject {
        val row = buildList {
            if (isRunning) {
                add(
                    ButtonSpec(
                        id = "quick_stop",
                        label = labels.btnStop,
                        commandData = labels.cmdDataStop,
                        primary = false,
                    ),
                )
            }
            add(
                ButtonSpec(
                    id = "quick_status",
                    label = labels.btnStatus,
                    commandData = labels.cmdDataStatus,
                    primary = true,
                ),
            )
            add(
                ButtonSpec(
                    id = "quick_fishing_progress",
                    label = labels.btnFishingProgress,
                    commandData = labels.cmdDataFishingProgress,
                    primary = false,
                ),
            )
            add(
                ButtonSpec(
                    id = "quick_fishing_summary",
                    label = labels.btnFishingSummary,
                    commandData = labels.cmdDataFishingSummary,
                    primary = false,
                ),
            )
            add(
                ButtonSpec(
                    id = "quick_menu",
                    label = labels.btnMenu,
                    commandData = labels.cmdDataMenu,
                    primary = false,
                ),
            )
        }
        return buildKeyboardJson(listOf(row))
    }

    /** 未绑定管理员账号时的极简引导按钮：仅提供 `/信息` 按钮，绝不暴露任何控制或状态按钮。 */
    fun buildUnboundHelpKeyboard(
        labels: QqBotCommandLabels = QqBotCommandLabels(),
    ): JsonObject = buildKeyboardJson(
        listOf(
            listOf(
                ButtonSpec(
                    id = "unbound_info",
                    label = labels.btnInfo,
                    commandData = labels.cmdDataInfo,
                    primary = true,
                ),
            ),
        ),
    )

    /** 按 QQ 官方 Bot API v2 结构构建 `keyboard` JSON 对象，并硬性限幅 `<= 5` 行且每行 `<= 5` 钮。 */
    fun buildKeyboardJson(rows: List<List<ButtonSpec>>): JsonObject {
        val boundedRows = rows
            .filter { it.isNotEmpty() }
            .take(MAX_ROWS)
            .map { it.take(MAX_BUTTONS_PER_ROW) }
        return buildJsonObject {
            putJsonObject("content") {
                putJsonArray("rows") {
                    for (row in boundedRows) {
                        addJsonObject {
                            putJsonArray("buttons") {
                                for (btn in row) {
                                    addJsonObject {
                                        put("id", btn.id)
                                        putJsonObject("render_data") {
                                            put("label", btn.label)
                                            put("visited_label", btn.label)
                                            put("style", if (btn.primary) STYLE_BLUE_PRIMARY else STYLE_GREY_OUTLINE)
                                        }
                                        putJsonObject("action") {
                                            put("type", ACTION_TYPE_COMMAND)
                                            putJsonObject("permission") {
                                                put("type", PERMISSION_EVERYONE)
                                            }
                                            put("data", btn.commandData)
                                            put("enter", true)
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}
