package aer.app.navhud

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.BroadcastReceiver
import android.content.res.Configuration
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Build
import android.os.IBinder
import androidx.core.app.NotificationCompat
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.launch
import java.text.SimpleDateFormat
import java.util.Locale

class BleConnectionService : Service() {

    private lateinit var bleManager: BleManager
    private val serviceJob = Job()
    private val serviceScope = CoroutineScope(Dispatchers.Main + serviceJob)

    /**
     * System day/night flips are pushed to the HUD even while navHUD is in the
     * background (the Activity may be stopped and would not recompose then).
     */
    private val configReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action != Intent.ACTION_CONFIGURATION_CHANGED) return
            val nightMask = resources.configuration.uiMode and Configuration.UI_MODE_NIGHT_MASK
            bleManager.sendTheme(nightMask == Configuration.UI_MODE_NIGHT_YES)
        }
    }

    override fun onCreate() {
        super.onCreate()
        bleManager = (application as NavHudApplication).bleManager
        createNotificationChannel()

        val filter = IntentFilter(Intent.ACTION_CONFIGURATION_CHANGED)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(configReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else {
            @Suppress("UnspecifiedRegisterReceiverFlag")
            registerReceiver(configReceiver, filter)
        }

        serviceScope.launch {
            combine(
                bleManager.isConnected,
                NavigationRepository.navInfo
            ) { isConnected, navInfo ->
                isConnected to navInfo
            }.collect { (isConnected, navInfo) ->
                updateNotification(isConnected, navInfo)
            }
        }

        // Push the phone's wall clock to the HUD. Check once a second, but
        // only write over BLE when HH:MM actually changes, to avoid flooding
        // the write queue. The HUD repaints just its top-right strip.
        serviceScope.launch {
            val fmt = SimpleDateFormat("HH:mm", Locale.getDefault())
            var lastSent: String? = null
            while (true) {
                val now = fmt.format(java.util.Date())
                if (now != lastSent) {
                    bleManager.sendTime(now)
                    lastSent = now
                }
                delay(1000)
            }
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val notification = createNotification(bleManager.isConnected.value, NavigationRepository.navInfo.value)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            startForeground(
                NOTIFICATION_ID,
                notification,
                android.content.pm.ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
            )
        } else {
            startForeground(NOTIFICATION_ID, notification)
        }

        // Ensure the connection loop is running
        bleManager.startConnectionLoop()

        return START_STICKY
    }

    private fun updateNotification(isConnected: Boolean, navInfo: NavInfo) {
        val notification = createNotification(isConnected, navInfo)
        val manager = getSystemService(NOTIFICATION_SERVICE) as NotificationManager
        manager.notify(NOTIFICATION_ID, notification)
    }

    private fun createNotification(isConnected: Boolean, navInfo: NavInfo): Notification {
        val intent = Intent(this, MainActivity::class.java)
        val pendingIntent = PendingIntent.getActivity(
            this, 0, intent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )

        val statusText = if (isConnected) "BLE Connected" else "BLE Disconnected"
        val navText = if (navInfo.isNavigating) {
            "${navInfo.instruction} - ${navInfo.details}"
        } else {
            "待机中 · 等待推送场景"
        }

        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle("NavHUD: $statusText")
            .setContentText(navText)
            .setSmallIcon(R.drawable.ic_launcher_foreground)
            .setContentIntent(pendingIntent)
            .setOngoing(true)
            .setSilent(true) // Don't make noise on every update
            .build()
    }

    override fun onDestroy() {
        super.onDestroy()
        serviceJob.cancel()
        bleManager.stopConnectionLoop()
        unregisterReceiver(configReceiver)
    }

    override fun onBind(intent: Intent?): IBinder? {
        return null
    }

    private fun createNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val serviceChannel = NotificationChannel(
                CHANNEL_ID,
                "NavHUD Service Channel",
                NotificationManager.IMPORTANCE_LOW // Low importance to avoid sound
            )
            val manager = getSystemService(NotificationManager::class.java)
            manager.createNotificationChannel(serviceChannel)
        }
    }

    companion object {
        const val CHANNEL_ID = "BleConnectionServiceChannel"
        const val NOTIFICATION_ID = 1
    }
}
