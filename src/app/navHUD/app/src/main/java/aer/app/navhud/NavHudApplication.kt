package aer.app.navhud

import android.app.Application

class NavHudApplication : Application() {

    lateinit var bleManager: BleManager

    override fun onCreate() {
        super.onCreate()
        instance = this
        bleManager = BleManager(this)
    }

    companion object {
        @Volatile
        var instance: NavHudApplication? = null
            private set
    }
}