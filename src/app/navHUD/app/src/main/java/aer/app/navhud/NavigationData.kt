package aer.app.navhud

import android.graphics.Bitmap
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

data class NavInfo(
    val instruction: String = "No Data",
    val details: String = "待机中",
    val subText: String = "",
    val icon: Bitmap? = null,
    val isNavigating: Boolean = false
)

object NavigationRepository {
    private val _navInfo = MutableStateFlow(NavInfo())
    val navInfo = _navInfo.asStateFlow()

    // ---- 读取链路诊断：直接显示在 App 界面，不依赖抓 logcat 的时机 ----
    private val _debugLines = MutableStateFlow<List<String>>(emptyList())
    val debugLines = _debugLines.asStateFlow()

    private val _a11yLastSeen = MutableStateFlow(0L)
    val a11yLastSeen = _a11yLastSeen.asStateFlow()

    private val timeFmt = SimpleDateFormat("HH:mm:ss", Locale.getDefault())

    fun debug(tag: String, msg: String) {
        val line = "${timeFmt.format(Date())} $tag: $msg"
        _debugLines.value = (_debugLines.value + line).takeLast(80)
    }

    fun a11yHeartbeat() {
        _a11yLastSeen.value = System.currentTimeMillis()
    }
    // ----------------------------------------------------------------

    fun update(instruction: String?, details: String?, subText: String?, icon: Bitmap?) {
        _navInfo.value = NavInfo(
            instruction ?: "No Instruction",
            details ?: "",
            subText ?: "",
            icon,
            isNavigating = true
        )
    }

    fun setNavigationStopped() {
        _navInfo.value = NavInfo(isNavigating = false)
    }
}
