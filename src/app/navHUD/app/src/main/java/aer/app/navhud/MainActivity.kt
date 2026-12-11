package aer.app.navhud

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.clickable
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import aer.app.navhud.ui.theme.NavHUDTheme

/**
 * navHUD companion app — open-source demo build.
 *
 * This build intentionally contains NO third-party navigation SDK. It focuses
 * on the self-developed parts of the project:
 *   - BLE connection + 128-byte packet framing
 *   - the NH2 navigation protocol (code / distance / road / next road / mode / speed)
 *   - simulated pushes to drive the HUD without a navigation app
 *   - automatic day/night theme mirroring to the display
 *
 * Use the buttons below to push a canned scenario to the ESP32 HUD over BLE.
 */
class MainActivity : ComponentActivity() {

    private lateinit var bleManager: BleManager

    private val requestPermissionLauncher = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { permissions ->
        if (permissions.values.all { it }) startBleService()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        bleManager = (application as NavHudApplication).bleManager
        enableEdgeToEdge()
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        requestBlePermissions()

        setContent {
            NavHUDTheme(dynamicColor = false) {
                // Mirror the phone's system day/night setting to the HUD.
                val darkTheme = isSystemInDarkTheme()
                LaunchedEffect(darkTheme) {
                    bleManager.sendTheme(darkTheme)
                }
                val isBleConnected by bleManager.isConnected.collectAsState()

                DemoScreen(
                    isBleConnected = isBleConnected,
                    onPush = { push ->
                        bleManager.sendNavigation(SimulatedPushes.buildPayload(push))
                    },
                    modifier = Modifier.padding(WindowInsets.systemBars.asPaddingValues())
                )
            }
        }
    }

    private fun startBleService() {
        val intent = Intent(this, BleConnectionService::class.java)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            startForegroundService(intent)
        } else {
            startService(intent)
        }
    }

    private fun requestBlePermissions() {
        val requiredPermissions = mutableListOf<String>()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            requiredPermissions.add(Manifest.permission.BLUETOOTH_SCAN)
            requiredPermissions.add(Manifest.permission.BLUETOOTH_CONNECT)
        }
        requiredPermissions.add(Manifest.permission.ACCESS_FINE_LOCATION)
        requiredPermissions.add(Manifest.permission.ACCESS_COARSE_LOCATION)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            requiredPermissions.add(Manifest.permission.POST_NOTIFICATIONS)
        }

        val granted = requiredPermissions.all {
            ContextCompat.checkSelfPermission(this, it) == PackageManager.PERMISSION_GRANTED
        }
        if (granted) startBleService() else requestPermissionLauncher.launch(requiredPermissions.toTypedArray())
    }
}

@Composable
fun DemoScreen(
    isBleConnected: Boolean,
    onPush: (SimPush) -> Unit,
    modifier: Modifier = Modifier
) {
    Column(
        modifier = modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(24.dp),
        horizontalAlignment = Alignment.CenterHorizontally
    ) {
        Text(
            text = "navHUD · BLE 演示",
            style = MaterialTheme.typography.headlineMedium,
            textAlign = TextAlign.Center
        )
        Spacer(modifier = Modifier.height(8.dp))
        Text(
            text = "通过蓝牙把模拟导航数据推送到 ESP32 HUD",
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.Center
        )

        Spacer(modifier = Modifier.height(16.dp))
        Text(
            text = if (isBleConnected) "● 蓝牙已连接" else "● 蓝牙未连接（设备名 navHUD）",
            color = if (isBleConnected) MaterialTheme.colorScheme.primary else MaterialTheme.colorScheme.error,
            modifier = Modifier.fillMaxWidth(),
            textAlign = TextAlign.Center
        )
        if (!isBleConnected) {
            Text(
                text = "未连接时按键仅写入日志；请先给 ESP32 上电，App 会自动连接。",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                textAlign = TextAlign.Center,
                modifier = Modifier.padding(top = 6.dp)
            )
        }

        Spacer(modifier = Modifier.height(24.dp))
        Text("选择一个场景推送", style = MaterialTheme.typography.titleSmall)
        Spacer(modifier = Modifier.height(8.dp))

        SimulatedPushes.presets.forEach { push ->
            Surface(
                shape = RoundedCornerShape(12.dp),
                color = MaterialTheme.colorScheme.surfaceVariant,
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(vertical = 4.dp)
                    .clickable { onPush(push) }
            ) {
                Row(
                    modifier = Modifier.padding(14.dp),
                    verticalAlignment = Alignment.CenterVertically
                ) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text(text = push.label, style = MaterialTheme.typography.titleMedium)
                        Text(
                            text = "${push.road} · ${push.distance} m",
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    }
                    Text(
                        "推送 ›",
                        style = MaterialTheme.typography.labelLarge,
                        color = MaterialTheme.colorScheme.primary
                    )
                }
            }
        }

        Spacer(modifier = Modifier.height(20.dp))
        Text(
            text = "提示：在 HUD 上横滑可进入音乐控制页，页面内三键控制手机正在播放的音乐。",
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            textAlign = TextAlign.Center
        )
    }
}
