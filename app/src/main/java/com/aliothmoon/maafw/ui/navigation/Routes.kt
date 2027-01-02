package com.aliothmoon.maafw.ui.navigation

import com.aliothmoon.maafw.ui.aggregator.AggregatorRoutes
import com.aliothmoon.maafw.ui.creatures.CreatureRoutes
import com.aliothmoon.maafw.ui.crop.CropWorkbenchRoutes
import com.aliothmoon.maafw.ui.footprints.FootprintsRoutes
import com.aliothmoon.maafw.ui.music.MusicWorkbenchRoutes

/**
 * 二级页面路由
 *
 * 主 tab（Home/Tasks/Schedule/Settings）由 AppRoot 的 HorizontalPager 承载，
 * 不进 NavHost；NavHost 只承载推入式子页面，主 tab 路由仅作空占位
 */
object Routes {
    const val HOME = "home"
    const val TASKS = "tasks"
    const val SCHEDULE = "schedule"
    const val SETTINGS = "settings"

    /** 主 tab 路由集合，用来判断当前是否停在主界面 */
    val mainTabs: Set<String> = setOf(HOME, TASKS, SCHEDULE, SETTINGS)

    /** 定时编辑；strategyId 取 "new" 表示新建，省略也按新建处理 */
    const val SCHEDULE_EDIT_NEW = "schedule_edit?strategyId=new"
    const val SCHEDULE_EDIT = "schedule_edit?strategyId={strategyId}"
    const val SCHEDULE_EDIT_ARG = "strategyId"
    fun scheduleEdit(strategyId: String) = "schedule_edit?strategyId=$strategyId"

    /** 定时触发日志 */
    const val SCHEDULE_TRIGGER_LOG = "schedule_trigger_log"

    /** 唤醒解锁：定时到点时的解锁方式（无密码 / 录制手势 / PIN） */
    const val SCHEDULE_WAKE_UNLOCK = "schedule_wake_unlock"

    /** 应用黑名单：后台模式的定时触发撞上这些应用在用就跳过 */
    const val SCHEDULE_APP_BLACKLIST = "schedule_app_blacklist"

    /** 历史运行日志列表 */
    const val RUN_LOG_ARCHIVE = "run_log_archive"

    /** 某一份历史日志的正文；file 是 `RunSessionLogFile.fileName` */
    const val RUN_LOG_DETAIL = "run_log_detail/{file}"
    const val RUN_LOG_DETAIL_ARG = "file"
    fun runLogDetail(fileName: String) = "run_log_detail/$fileName"

    /** 通知设置：系统事件通知档位 + 外部推送渠道 */
    const val NOTIFICATION_SETTINGS = "notification_settings"

    /** 运行通知样式：显示内容、进度条颜色、图标；从通知设置页的「运行通知」一节进 */
    const val LIVE_STYLE = "live_style"

    /** 自定义背景：选图裁剪与不透明度、遮罩、模糊 */
    const val WALLPAPER = "wallpaper"

    /** 错误日志（app 自身的警告与错误） */
    const val APP_LOG = "app_log"

    /** 某一份错误日志的正文；file 是 `AppLogFileInfo.name` */
    const val APP_LOG_DETAIL = "app_log_detail/{file}"
    const val APP_LOG_DETAIL_ARG = "file"
    fun appLogDetail(fileName: String) = "app_log_detail/$fileName"

    /** 独立外部 MCP 本地控制桥设置页 */
    const val MCP_SETTINGS = "mcp_settings"

    /** 独立 BYOK AI 助手设置页 */
    const val AI_SETTINGS = "ai_settings"

    /** 独立 BYOK AI 助手工作台（对话 / 日志诊断 / 公告提码） */
    const val AI_ASSISTANT = "ai_assistant"

    /** 岛屿缓存地图交互编辑器（白名单/黑名单框选、点选树、障碍笔刷、离线 zip 导入导出） */
    const val ISLAND_MAP_EDITOR = "island_map_editor"

    /** 鱼获统计与效率报表（日历热力图、趋势图、品质占比、模式对比与鱼种榜单） */
    const val FISHING_STATS = "fishing_stats"

    /** 杂交种花工作台（多目标求解器、精确产出分布、库存推荐与自动摆阵参数） */
    const val FLOWER_WORKBENCH = "flower_workbench"

    /** 菜谱工作台（全量菜谱检索、食材配方、友邻赠礼与完美售价试算） */
    const val RECIPE_WORKBENCH = "recipe_workbench"

    /** 兑换码中心（在线同步、自定义管理与批量兑换记录） */
    const val REDEEM_CODES = "redeem_codes"

    /** 在线公告中心（两阶段增量同步、已读管理与安全外链） */
    const val ANNOUNCEMENTS = "announcements"

    /** 配肥箱多槽位倒计时与到期通知提醒（向后兼容保留） */
    const val COMPOST_TIMER = "compost_timer"

    /** 农作物图鉴、焕彩诱变、进度等级、菜市行情与配肥中心工作台 */
    const val CROP_WORKBENCH = CropWorkbenchRoutes.CROP_WORKBENCH

    /** 独立生物百科、实时游戏时钟与捕捉计划器工作台 */
    const val CREATURE_WORKBENCH = CreatureRoutes.CREATURE_WORKBENCH

    /** 常驻足迹图鉴、进度管理与下一档推荐工作台（#1947） */
    const val FOOTPRINTS_HANDBOOK = FootprintsRoutes.FOOTPRINTS_HANDBOOK

    /** 自动音乐工作台（布谷小调曲库、MIDI/音频离线扒谱、七音阶地砖模板与自动演奏） */
    const val MUSIC_WORKBENCH = MusicWorkbenchRoutes.MUSIC_WORKBENCH

    /** 星空街市轮换日历、梗力收购短评队列与集市收益试算 */
    const val GALACTIC_BAZAAR = "galactic_bazaar"

    /** 线上聚合站五频道广场（格连商店 / 今日菜价 / 特色花卉 / 寄卖 / 求购 + 购物清单 / 菜价提醒） */
    const val AGGREGATOR = AggregatorRoutes.AGGREGATOR

    /** 本地焕彩鱼获与奇迹盛宴脱敏截图相册 */
    const val LOCAL_GALLERY = "local_gallery"

    /** 生活与制造总工作台（家具/服饰图鉴、愿望单、6 页签背包库存与制造队列收益排行） */
    const val LIVING_WORKBENCH = "living_workbench"

    /** 星海图鉴、丰饶宝箱 32 张创想卡、星锚规划与梦冠攻略工作台 */
    const val STARSEA_WORKBENCH = "starsea_workbench"
    const val STARSEA_WORKBENCH_ROUTE = "starsea_workbench?isletId={isletId}"
    const val STARSEA_ISLET_ID_ARG = "isletId"
    fun starseaWorkbench(isletId: String? = null): String =
        if (isletId.isNullOrBlank()) {
            STARSEA_WORKBENCH
        } else {
            "$STARSEA_WORKBENCH?$STARSEA_ISLET_ID_ARG=${encodeQueryArg(isletId)}"
        }

    /** 独立友邻图鉴与实测送礼规划工作台 */
    const val NEIGHBOR_HANDBOOK = "neighbor_handbook"
    const val NEIGHBOR_HANDBOOK_ROUTE = "neighbor_handbook?neighborId={neighborId}"
    const val NEIGHBOR_ID_ARG = "neighborId"
    fun neighborHandbook(neighborId: String? = null): String =
        if (neighborId.isNullOrBlank()) {
            NEIGHBOR_HANDBOOK
        } else {
            "$NEIGHBOR_HANDBOOK?$NEIGHBOR_ID_ARG=${encodeQueryArg(neighborId)}"
        }

    /** 独立每日清单工作台（跨服日切倒计时、自定义条目与真实 10 人友邻快捷打卡） */
    const val DAILY_CHECKLIST = "daily_checklist"

    /** ONNX 视觉模型离线推理性能基准测速页 */
    const val ONNX_BENCHMARK = "onnx_benchmark"

    private fun encodeQueryArg(value: String): String =
        java.net.URLEncoder.encode(value, Charsets.UTF_8.name()).replace("+", "%20")
}
