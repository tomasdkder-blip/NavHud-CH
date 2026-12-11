package aer.app.navhud

import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.media.AudioManager
import android.media.session.MediaController
import android.media.session.MediaSessionManager
import android.media.session.PlaybackState
import android.provider.Settings
import android.util.Log
import android.view.KeyEvent

/**
 * Executes the music commands that arrive from the HUD over BLE (NHC|P/N/B).
 *
 * Primary path (no permission needed): inject media key events via AudioManager.
 * This is what a wired headset button does, so most players (NetEase Cloud,
 * QQ Music, system player, Spotify...) honour it.
 *
 * Fallback path (only if the user has explicitly granted notification access
 * in system settings): use MediaSessionManager to talk to the active session
 * directly. Some ROMs swallow injected key events; this path still works there.
 * Notification access is NEVER requested automatically and NO notification
 * content is ever read.
 */
class MediaControl(private val context: Context) {

    private val audio: AudioManager =
        context.getSystemService(Context.AUDIO_SERVICE) as AudioManager

    fun playPause() = dispatch(KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE)
    fun next() = dispatch(KeyEvent.KEYCODE_MEDIA_NEXT)
    fun previous() = dispatch(KeyEvent.KEYCODE_MEDIA_PREVIOUS)

    private fun dispatch(keyCode: Int) {
        if (tryActiveSession(keyCode)) return
        try {
            audio.dispatchMediaKeyEvent(KeyEvent(KeyEvent.ACTION_DOWN, keyCode))
            audio.dispatchMediaKeyEvent(KeyEvent(KeyEvent.ACTION_UP, keyCode))
            Log.d(TAG, "dispatched media key $keyCode")
        } catch (e: Exception) {
            Log.e(TAG, "dispatchMediaKeyEvent failed", e)
        }
    }

    /** True when the user enabled navHUD in the notification-access settings. */
    private fun hasNotificationAccess(): Boolean {
        val flat = Settings.Secure.getString(
            context.contentResolver, "enabled_notification_listeners"
        ) ?: return false
        val pkg = context.packageName
        return flat.split(':').any { entry ->
            ComponentName.unflattenFromString(entry)?.packageName == pkg
        }
    }

    /**
     * Optional precision path. Returns false (and lets the key event run) when
     * access is not granted or anything goes wrong.
     */
    private fun tryActiveSession(keyCode: Int): Boolean {
        if (!hasNotificationAccess()) return false
        return try {
            val manager = context.getSystemService(Context.MEDIA_SESSION_SERVICE)
                    as? MediaSessionManager ?: return false
            val component = ComponentName(context, MediaSessionListener::class.java)
            val controllers: List<MediaController> = manager.getActiveSessions(component)
            val controller = controllers.firstOrNull() ?: return false
            when (keyCode) {
                KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE -> {
                    val state = controller.playbackState?.state
                    if (state == PlaybackState.STATE_PLAYING) controller.transportControls.pause()
                    else controller.transportControls.play()
                }
                KeyEvent.KEYCODE_MEDIA_NEXT -> controller.transportControls.skipToNext()
                KeyEvent.KEYCODE_MEDIA_PREVIOUS -> controller.transportControls.skipToPrevious()
                else -> return false
            }
            Log.d(TAG, "controlled active session for key $keyCode")
            true
        } catch (e: Exception) {
            Log.w(TAG, "active session control unavailable, falling back to key event", e)
            false
        }
    }

    companion object {
        private const val TAG = "MediaControl"

        /** Settings page for the optional fallback. Only opened on user request. */
        fun notificationAccessSettingsIntent(): Intent =
            Intent(Settings.ACTION_NOTIFICATION_LISTENER_SETTINGS)
    }
}
