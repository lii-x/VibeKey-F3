package com.vibekey.f3.voice

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import com.vibekey.f3.MainActivity
import com.vibekey.f3.R

/**
 * Keeps the app process at foreground-service importance so the microphone can be used while a
 * third-party app (for example Douyin) is in front. Android 9+ silences background AudioRecord
 * and AppOps blocks RECORD_AUDIO for ordinary background processes.
 *
 * The service is started from visible UI (MainActivity, or the connectivity of the accessibility
 * service) which satisfies the Android 12+ background foreground-service start restrictions. It
 * stays in the foreground while the app process lives so a key press from an accessibility event
 * can create the Vosk AudioRecord immediately without starting a service from the background.
 */
class VoiceForegroundService : Service() {
    override fun onCreate() {
        super.onCreate()
        isRunning = true
        ensureChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val notification = buildNotification()
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(NOTIFICATION_ID, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE)
            } else {
                startForeground(NOTIFICATION_ID, notification)
            }
            notificationShown = true
        } catch (t: Throwable) {
            Log.w(TAG, "startForeground failed", t)
            notificationShown = false
        }
        return START_STICKY
    }

    override fun onDestroy() {
        isRunning = false
        notificationShown = false
        try {
            stopForeground(STOP_FOREGROUND_REMOVE)
        } catch (_: Throwable) {
        }
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun ensureChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) return
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as? NotificationManager ?: return
        if (nm.getNotificationChannel(CHANNEL_ID) != null) return
        val channel = NotificationChannel(
            CHANNEL_ID,
            "语音输入状态",
            NotificationManager.IMPORTANCE_LOW,
        ).apply {
            description = "VibeKey 在后台准备语音输入时显示"
            setShowBadge(false)
            lockscreenVisibility = Notification.VISIBILITY_PUBLIC
        }
        nm.createNotificationChannel(channel)
    }

    private fun buildNotification(): Notification {
        val open = PendingIntent.getActivity(
            this,
            0,
            Intent(this, MainActivity::class.java).apply {
                addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP)
            },
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.drawable.ic_stat_voice)
            .setContentTitle("VibeKey 语音输入待命")
            .setContentText("在任意应用按语音键即可说话，识别在本机离线完成")
            .setContentIntent(open)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .build()
    }

    companion object {
        private const val TAG = "VibeKeyFgs"
        private const val CHANNEL_ID = "vibekey_voice"
        private const val NOTIFICATION_ID = 1001

        @Volatile
        var isRunning: Boolean = false
            private set

        @Volatile
        private var notificationShown: Boolean = false

        /** Safe to call from any foreground/visible context. Returns false if the OS refused. */
        fun start(context: Context): Boolean {
            if (isRunning && notificationShown) return true
            return try {
                ContextCompat.startForegroundService(
                    context.applicationContext,
                    Intent(context.applicationContext, VoiceForegroundService::class.java),
                )
                true
            } catch (t: Throwable) {
                Log.w(TAG, "startForegroundService refused: ${t.javaClass.simpleName}: ${t.message}")
                false
            }
        }

        fun stop(context: Context) {
            try {
                context.applicationContext.stopService(
                    Intent(context.applicationContext, VoiceForegroundService::class.java)
                )
            } catch (_: Throwable) {
            }
        }
    }
}