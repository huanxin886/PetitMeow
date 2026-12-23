package com.aliothmoon.maafw.ui.tasks

import androidx.compose.runtime.staticCompositionLocalOf

/**
 * 在不修改 [TaskWorkspace] 签名的前提下，将任务页的「打开在线兑换码全屏页」导航回调透传给 [TaskOptionSheet]。
 * 为 null 时由 [TaskOptionContent] 回退至内置弹窗，保持独立预览与旧调用方兼容。
 */
internal val LocalOpenRedeemCodes = staticCompositionLocalOf<(() -> Unit)?> { null }
