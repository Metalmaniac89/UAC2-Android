package com.tonex.uac2

import android.Manifest
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.app.ServiceCompat
import androidx.core.content.ContextCompat
import java.util.concurrent.atomic.AtomicReference

/**
 * Android 14/15 (`targetSdk = 35`) compliant Foreground Service that keeps userspace UAC2
 * full-duplex USB audio streaming, WAV recording, and backing-track playback alive with
 * zero XRUNs when the screen turns off or the app enters the background.
 *
 * Usage:
 * - Call [start] when a UAC2 full-duplex session becomes active.
 * - Call [updateStatus] whenever recording/monitor status changes.
 * - Call [stop] on session stop or USB detach.
 * - Register a stop callback via [setOnStopRequestedListener] so tapping **Stop** in the
 *   notification cleanly stops the active [TonexUac2Client] or [Uac2CaptureSession].
 */
class Uac2AudioForegroundService : Service() {

    private var wakeLock: PowerManager.WakeLock? = null

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        ensureNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_STOP_FROM_NOTIFICATION -> {
                Log.i(TAG, "Stop action tapped in notification")
                stopListener.get()?.invoke()
                stopForegroundAndSelf()
                return START_NOT_STICKY
            }
            ACTION_STOP_SERVICE -> {
                stopForegroundAndSelf()
                return START_NOT_STICKY
            }
            ACTION_UPDATE_STATUS -> {
                if (isRunning) {
                    val title = intent.getStringExtra(EXTRA_TITLE) ?: DEFAULT_TITLE
                    val text = intent.getStringExtra(EXTRA_TEXT) ?: DEFAULT_TEXT
                    val nm = getSystemService(NotificationManager::class.java)
                    nm?.notify(NOTIFICATION_ID, buildNotification(title, text))
                } else {
                    // Never resurrect a stopped foreground service from a late status update.
                    stopSelf()
                }
                return START_NOT_STICKY
            }
            else -> {
                val title = intent?.getStringExtra(EXTRA_TITLE) ?: DEFAULT_TITLE
                val text = intent?.getStringExtra(EXTRA_TEXT) ?: DEFAULT_TEXT
                startAsForeground(title, text)
                return START_NOT_STICKY
            }
        }
    }

    override fun onDestroy() {
        isRunning = false
        releaseWakeLock()
        super.onDestroy()
    }

    private fun startAsForeground(title: String, text: String) {
        ensureNotificationChannel()
        val notification = buildNotification(title, text)
        val candidateTypes = resolveForegroundServiceTypeCandidates()
        var lastError: Throwable? = null
        for (types in candidateTypes) {
            try {
                ServiceCompat.startForeground(this, NOTIFICATION_ID, notification, types)
                isRunning = true
                acquireWakeLock()
                return
            } catch (se: SecurityException) {
                lastError = se
                Log.w(
                    TAG,
                    "startForeground(types=0x${types.toString(16)}) threw SecurityException; trying narrower type",
                    se,
                )
            } catch (t: Throwable) {
                lastError = t
                break
            }
        }
        Log.e(TAG, "Unable to promote Uac2AudioForegroundService to foreground", lastError)
        stopSelf()
    }

    private fun resolveForegroundServiceTypeCandidates(): List<Int> {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) {
            return listOf(0)
        }
        val mediaPlayback = ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK
        val hasMicPerm = ContextCompat.checkSelfPermission(
            this,
            Manifest.permission.RECORD_AUDIO,
        ) == PackageManager.PERMISSION_GRANTED

        val candidates = ArrayList<Int>(3)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            val connectedMedia = mediaPlayback or ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
            if (hasMicPerm) {
                candidates.add(connectedMedia or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE)
            }
            candidates.add(connectedMedia)
            candidates.add(mediaPlayback)
        } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            if (hasMicPerm) {
                candidates.add(mediaPlayback or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE)
            }
            candidates.add(mediaPlayback)
        } else {
            candidates.add(mediaPlayback)
        }
        return candidates
    }

    private fun stopForegroundAndSelf() {
        isRunning = false
        releaseWakeLock()
        runCatching {
            ServiceCompat.stopForeground(this, ServiceCompat.STOP_FOREGROUND_REMOVE)
        }
        stopSelf()
    }

    private fun acquireWakeLock() {
        if (wakeLock?.isHeld == true) return
        runCatching {
            val pm = getSystemService(PowerManager::class.java) ?: return
            val wl = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "$packageName:Uac2AudioStreaming")
            wl.setReferenceCounted(false)
            // Bounded 4-hour safety timeout; explicitly released in onDestroy/stop
            wl.acquire(WAKE_LOCK_TIMEOUT_MS)
            wakeLock = wl
        }.onFailure { err ->
            Log.w(TAG, "Could not acquire partial WakeLock for screen-off USB streaming", err)
        }
    }

    private fun releaseWakeLock() {
        val wl = wakeLock
        wakeLock = null
        if (wl != null && wl.isHeld) {
            runCatching { wl.release() }
        }
    }

    private fun ensureNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val nm = getSystemService(NotificationManager::class.java) ?: return
            if (nm.getNotificationChannel(CHANNEL_ID) == null) {
                val channel = NotificationChannel(
                    CHANNEL_ID,
                    "UAC2 Audio Streaming",
                    NotificationManager.IMPORTANCE_LOW,
                ).apply {
                    description = "Keeps full-duplex USB audio capture, monitoring, and playback active when screen is off."
                    setShowBadge(false)
                }
                nm.createNotificationChannel(channel)
            }
        }
    }

    private fun buildNotification(title: String, text: String): Notification {
        val stopIntent = Intent(this, Uac2AudioForegroundService::class.java).apply {
            action = ACTION_STOP_FROM_NOTIFICATION
        }
        val stopPendingIntent = PendingIntent.getService(
            this,
            REQUEST_CODE_STOP,
            stopIntent,
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
        )

        val launchIntent = packageManager.getLaunchIntentForPackage(packageName)?.apply {
            flags = Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        val contentPendingIntent = launchIntent?.let {
            PendingIntent.getActivity(
                this,
                REQUEST_CODE_CONTENT,
                it,
                PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
            )
        }

        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle(title)
            .setContentText(text)
            .setSmallIcon(android.R.drawable.stat_sys_headset)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setCategory(NotificationCompat.CATEGORY_SERVICE)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .setForegroundServiceBehavior(NotificationCompat.FOREGROUND_SERVICE_IMMEDIATE)
            .apply {
                if (contentPendingIntent != null) {
                    setContentIntent(contentPendingIntent)
                }
            }
            .addAction(
                android.R.drawable.ic_media_pause,
                "Stop",
                stopPendingIntent,
            )
            .build()
    }

    companion object {
        private const val TAG = "Uac2AudioFgs"
        const val CHANNEL_ID = "tonex_uac2_streaming"
        const val NOTIFICATION_ID = 44100

        private const val ACTION_START = "com.tonex.uac2.action.FGS_START"
        private const val ACTION_UPDATE_STATUS = "com.tonex.uac2.action.FGS_UPDATE"
        private const val ACTION_STOP_SERVICE = "com.tonex.uac2.action.FGS_STOP"
        private const val ACTION_STOP_FROM_NOTIFICATION = "com.tonex.uac2.action.FGS_STOP_USER"

        private const val EXTRA_TITLE = "extra_title"
        private const val EXTRA_TEXT = "extra_text"

        private const val REQUEST_CODE_STOP = 1001
        private const val REQUEST_CODE_CONTENT = 1002
        private const val WAKE_LOCK_TIMEOUT_MS = 4L * 60L * 60L * 1000L

        private const val DEFAULT_TITLE = "TONEX Plug Full-Duplex Active"
        private const val DEFAULT_TEXT = "44.1 kHz USB Audio Streaming"

        private val stopListener = AtomicReference<(() -> Unit)?>(null)

        @Volatile
        var isRunning: Boolean = false
            private set

        fun setOnStopRequestedListener(listener: (() -> Unit)?) {
            stopListener.set(listener)
        }

        fun clearOnStopRequestedListener(expected: () -> Unit) {
            stopListener.compareAndSet(expected, null)
        }

        fun start(
            context: Context,
            title: String = DEFAULT_TITLE,
            text: String = DEFAULT_TEXT,
        ) {
            val appCtx = context.applicationContext
            val intent = Intent(appCtx, Uac2AudioForegroundService::class.java).apply {
                action = ACTION_START
                putExtra(EXTRA_TITLE, title)
                putExtra(EXTRA_TEXT, text)
            }
            runCatching {
                ContextCompat.startForegroundService(appCtx, intent)
            }.onFailure { err ->
                Log.w(TAG, "Could not start Uac2AudioForegroundService", err)
            }
        }

        fun updateStatus(
            context: Context,
            title: String = DEFAULT_TITLE,
            text: String,
        ) {
            if (!isRunning) return
            val appCtx = context.applicationContext
            val intent = Intent(appCtx, Uac2AudioForegroundService::class.java).apply {
                action = ACTION_UPDATE_STATUS
                putExtra(EXTRA_TITLE, title)
                putExtra(EXTRA_TEXT, text)
            }
            runCatching {
                appCtx.startService(intent)
            }.onFailure { err ->
                Log.w(TAG, "Could not update Uac2AudioForegroundService notification", err)
            }
        }

        fun stop(context: Context) {
            val appCtx = context.applicationContext
            runCatching {
                appCtx.stopService(Intent(appCtx, Uac2AudioForegroundService::class.java))
            }.onFailure { err ->
                Log.w(TAG, "Could not stop Uac2AudioForegroundService", err)
            }
        }
    }
}
