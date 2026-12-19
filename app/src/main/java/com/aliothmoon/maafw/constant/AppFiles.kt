package com.aliothmoon.maafw.constant

import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry

/**
 * 外部私有目录（getExternalFilesDir(null)）下的固定子路径。
 * 特权进程是 shell 身份，只有这里既写得进又和 app 看到同一份。
 *
 * 路径常量统一收口至 [AppStorageRegistry]，保持单一路径真源。
 */
object AppFiles {
    /** 运行日志树：Timber、native MaaFramework、定时触发记录、缓存帧 */
    const val LOG_DIR = AppStorageRegistry.DIR_LOG

    /** 启动诊断树：服务绑定/启动 trace、root launcher 输出、logcat 抓取 */
    const val DEBUG_DIR = AppStorageRegistry.DIR_DEBUG

    /** PI 解包树：native MaaFramework 只认文件系统路径，从 assets 解到这里 */
    const val PI_DIR = AppStorageRegistry.DIR_PI

    /** [LOG_DIR] 下：缓存帧轮转目录 */
    const val FOCUS_DIR = AppStorageRegistry.DIR_FOCUS

    /** [LOG_DIR] 下：用户手动截取的虚拟屏画面 */
    const val MANUAL_SCREENSHOT_DIR = AppStorageRegistry.DIR_MANUAL_SCREENSHOT

    /** [LOG_DIR] 下：未捕获异常现场 */
    const val CRASH_DIR = AppStorageRegistry.DIR_CRASH

    /** [LOG_DIR] 下：特权进程被杀后由下一个特权进程翻出的系统日志 */
    const val PRIVILEGED_DEATH_DIR = AppStorageRegistry.DIR_PRIVILEGED_DEATH

    /** [DEBUG_DIR] 下：logcat 抓取目录，按进程分子目录（core=特权进程，app=App 进程） */
    const val LOGCAT_DIR = AppStorageRegistry.DIR_LOGCAT
    const val LOGCAT_CORE_DIR = AppStorageRegistry.DIR_LOGCAT_CORE
    const val LOGCAT_APP_DIR = AppStorageRegistry.DIR_LOGCAT_APP

    /** 用户持久化统计与自定义序列根目录 */
    const val FISHING_STATS_DIR = AppStorageRegistry.DIR_FISHING_STATS
    const val HARVEST_STATS_DIR = AppStorageRegistry.DIR_HARVEST_STATS
    const val ACCOUNT_STATS_DIR = AppStorageRegistry.DIR_ACCOUNT_STATS
    const val CUSTOM_SEQUENCES_DIR = AppStorageRegistry.DIR_CUSTOM_SEQUENCES
    const val STORAGE_META_DIR = AppStorageRegistry.DIR_STORAGE_META
}

