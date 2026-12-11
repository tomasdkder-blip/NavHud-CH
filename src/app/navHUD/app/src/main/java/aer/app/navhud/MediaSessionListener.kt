package aer.app.navhud

import android.service.notification.NotificationListenerService

/**
 * Empty notification-listener component used ONLY as the ComponentName passed
 * to MediaSessionManager.getActiveSessions() in the optional music-control
 * fallback (see MediaControl). It does not read, log or forward any
 * notification content.
 *
 * It stays dormant unless the user explicitly enables "notification access"
 * for navHUD in system settings, which is never requested automatically.
 */
class MediaSessionListener : NotificationListenerService()
