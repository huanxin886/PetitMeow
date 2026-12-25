package com.aliothmoon.maafw.compost

import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.content.Context
import android.content.Intent
import android.os.Build
import androidx.core.app.NotificationCompat
import androidx.core.app.NotificationManagerCompat
import com.aliothmoon.maafw.MainActivity
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.resolve
import com.aliothmoon.maafw.i18n.uiTextOf
import timber.log.Timber
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter

/** 配肥到期提醒通知网关（纯接口抽象，便于 JVM 单测验证只提醒一次语义）。 */
interface CompostReminderGateway {
    fun notifyBatchReady(slot: CompostSlotRecord): Boolean
}

object NoOpCompostReminderGateway : CompostReminderGateway {
    override fun notifyBatchReady(slot: CompostSlotRecord): Boolean = false
}

/**
 * Android 系统通知实现：使用独立渠道与槽位隔离 ID 派发配肥到期提醒。
 *
 * 不触碰 `notification/remote/`，且所有文案走三语字符串资源，无明文隐私字段。
 */
class AndroidCompostReminderNotifier(
    context: Context,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
) : CompostReminderGateway {
    private val appContext = context.applicationContext
    private val manager =
        appContext.getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager

    @Volatile
    private var channelReady = false

    override fun notifyBatchReady(slot: CompostSlotRecord): Boolean {
        if (!NotificationManagerCompat.from(appContext).areNotificationsEnabled()) {
            Timber.w("CompostReminder skipped: POST_NOTIFICATIONS disabled")
            return false
        }
        ensureChannel()
        val slotTitle = slot.label.ifBlank {
            uiTextOf(R.string.compost_slot_default_name_fmt, slot.slotIndex).resolve(appContext)
        }
        val hours = slot.durationMinutes / 60
        val minutes = slot.durationMinutes % 60
        val dueText = runCatching {
            Instant.ofEpochMilli(slot.dueAtMs).atZone(zoneId).format(DUE_TIME_FMT)
        }.getOrDefault("--:--")

        val title = uiTextOf(R.string.compost_notify_ready_title_fmt, slotTitle).resolve(appContext)
        val body = uiTextOf(
            R.string.compost_notify_ready_body_fmt,
            slot.bags,
            hours,
            minutes,
            dueText,
        ).resolve(appContext)

        val intent = Intent(appContext, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        val notifyId = NOTIFY_ID_BASE + slot.slotIndex
        val pendingIntent = PendingIntent.getActivity(
            appContext,
            notifyId,
            intent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        )
        val notification = NotificationCompat.Builder(appContext, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_notification)
            .setContentTitle(title)
            .setContentText(body)
            .setStyle(NotificationCompat.BigTextStyle().bigText(body))
            .setContentIntent(pendingIntent)
            .setPriority(NotificationCompat.PRIORITY_HIGH)
            .setCategory(NotificationCompat.CATEGORY_REMINDER)
            .setAutoCancel(true)
            .setDefaults(NotificationCompat.DEFAULT_ALL)
            .build()

        return runCatching {
            manager.notify(notifyId, notification)
            true
        }.onFailure { err ->
            Timber.w(err, "CompostReminder: failed to post notification for slot=%d", slot.slotIndex)
        }.getOrDefault(false)
    }

    private fun ensureChannel() {
        if (channelReady || Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val channel = NotificationChannel(
            CHANNEL_ID,
            uiTextOf(R.string.compost_notify_channel_name).resolve(appContext),
            NotificationManager.IMPORTANCE_HIGH,
        ).apply {
            description = uiTextOf(R.string.compost_notify_channel_desc).resolve(appContext)
        }
        manager.createNotificationChannel(channel)
        channelReady = true
    }

    companion object {
        const val CHANNEL_ID = "compost_timer_reminders"
        private const val NOTIFY_ID_BASE = 46_200
        private val DUE_TIME_FMT: DateTimeFormatter = DateTimeFormatter.ofPattern("MM-dd HH:mm")
    }
}
