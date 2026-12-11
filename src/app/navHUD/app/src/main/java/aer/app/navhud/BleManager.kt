package aer.app.navhud

import android.Manifest
import android.bluetooth.*
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.ParcelUuid
import android.util.Log
import androidx.core.app.ActivityCompat
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import java.util.LinkedList
import java.util.Queue
import java.util.UUID

class BleManager(private val context: Context) {

    private val _isConnected = MutableStateFlow(false)
    val isConnected = _isConnected.asStateFlow()

    private val _isReady = MutableStateFlow(false)
    val isReady = _isReady.asStateFlow()

    private val writeQueue: Queue<ByteArray> = LinkedList()
    private var isWriting = false
    private var connectionJob: Job? = null
    @Volatile private var isScanning = false
    /** Last known system dark/light setting, replayed when BLE becomes ready. */
    @Volatile private var lastDarkTheme: Boolean? = null
    /** Last wall clock "HH:MM" sent to the HUD, replayed on reconnect. */
    @Volatile private var lastTime: String? = null

    private val bluetoothAdapter: BluetoothAdapter by lazy {
        val bluetoothManager = context.getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager
        bluetoothManager.adapter
    }

    private val bleScanner by lazy {
        bluetoothAdapter.bluetoothLeScanner
    }

    private var gatt: BluetoothGatt? = null
    private var navHudCharacteristic: BluetoothGattCharacteristic? = null
    private var txCharacteristic: BluetoothGattCharacteristic? = null
    private val mediaControl = MediaControl(context)

    fun startConnectionLoop() {
        if (connectionJob?.isActive == true) return
        connectionJob = CoroutineScope(Dispatchers.Default).launch {
            while (true) {
                if (_isConnected.value) {
                    // If connected, perform a keep-alive check
                    if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED) {
                        val rssiCallSuccess = gatt?.readRemoteRssi()
                        if (rssiCallSuccess == false) {
                             Log.e("BleManager", "Keep-alive: readRemoteRssi() call failed immediately. Forcing disconnect.")
                            _isConnected.value = false
                            _isReady.value = false
                        }
                    }
                } else {
                    // If not connected, run a scan window
                    Log.d("BleManager", "Starting 4-second scan window...")
                    startScan()
                    delay(4000)
                    stopScan()
                }
                delay(5000) // Wait 5 seconds before the next loop
            }
        }
    }

    fun stopConnectionLoop() {
        connectionJob?.cancel()
        stopScan()
        if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED) {
            gatt?.close()
        }
    }

    private fun startScan() {
        if (isScanning) return
        if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_SCAN) != PackageManager.PERMISSION_GRANTED) return
        if (!bluetoothAdapter.isEnabled) return

        isScanning = true
        val scanFilter = ScanFilter.Builder()
            .setServiceUuid(ParcelUuid(SERVICE_UUID))
            .build()
        val scanSettings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
        
        bleScanner.startScan(listOf(scanFilter), scanSettings, scanCallback)
        Log.d("BleManager", "Scan started with UUID filter: $SERVICE_UUID")
    }

    private fun stopScan() {
        if (!isScanning) return
        if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED) {
            isScanning = false
            bleScanner.stopScan(scanCallback)
            Log.d("BleManager", "Scan stopped.")
        }
    }

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            Log.d("BleManager", "Found device matching UUID filter. Stopping scan and connecting.")
            stopScan()
            
            val device = result.device
            if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED) return
            device.connectGatt(context, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
        }
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(gatt: BluetoothGatt, status: Int, newState: Int) {
            val deviceAddress = gatt.device.address
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                _isConnected.value = true
                this@BleManager.gatt = gatt
                Log.d("BLEconnection", "Device $deviceAddress connected.")
                if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED) {
                    gatt.requestMtu(155)
                }
            } else {
                _isConnected.value = false
                _isReady.value = false
                navHudCharacteristic = null
                txCharacteristic = null
                writeQueue.clear()
                isWriting = false
                if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED) {
                    gatt.close()
                }
                this@BleManager.gatt = null
                Log.d("BLEconnection", "Device $deviceAddress disconnected with status: $status")
            }
        }

        override fun onReadRemoteRssi(gatt: BluetoothGatt?, rssi: Int, status: Int) {
            super.onReadRemoteRssi(gatt, rssi, status)
            if (status == BluetoothGatt.GATT_SUCCESS) {
                Log.d("BleManager", "Keep-alive RSSI read successful. Connection is active.")
            } else {
                Log.e("BleManager", "Keep-alive RSSI read failed. Assuming disconnection.")
                _isConnected.value = false
                _isReady.value = false
            }
        }

        override fun onMtuChanged(gatt: BluetoothGatt?, mtu: Int, status: Int) {
            Log.d("BleManager", "MTU changed to $mtu, status: $status")
            if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED) {
                gatt?.discoverServices()
            }
        }

        override fun onServicesDiscovered(gatt: BluetoothGatt, status: Int) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                _isReady.value = false
                return
            }
            val service = gatt.getService(SERVICE_UUID)
            navHudCharacteristic = service?.getCharacteristic(CHARACTERISTIC_UUID)
            txCharacteristic = service?.getCharacteristic(TX_CHARACTERISTIC_UUID)
            if (navHudCharacteristic == null) {
                _isReady.value = false
                return
            }

            // Subscribe to the HUD's uplink notify characteristic. The CCCD
            // write must finish before any characteristic write starts, so
            // markReady() is deferred to onDescriptorWrite.
            val tx = txCharacteristic
            val cccd = tx?.getDescriptor(CCCD_UUID)
            if (tx != null && cccd != null && hasConnectPermission()) {
                gatt.setCharacteristicNotification(tx, true)
                val ok = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    gatt.writeDescriptor(cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)
                    true
                } else {
                    @Suppress("DEPRECATION")
                    cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                    @Suppress("DEPRECATION")
                    gatt.writeDescriptor(cccd)
                }
                Log.d("BleManager", "CCCD subscribe requested (ok=$ok)")
                if (!ok) {
                    markReady()
                } else {
                    // Some stacks never deliver onDescriptorWrite. Keep the
                    // downlink usable instead of staying un-ready forever.
                    CoroutineScope(Dispatchers.Default).launch {
                        delay(2000)
                        if (!_isReady.value) {
                            Log.w("BleManager", "CCCD write callback timed out; forcing ready")
                            markReady()
                        }
                    }
                }
            } else {
                // Older firmware without the TX characteristic: still usable
                // for downlink navigation / theme commands.
                markReady()
            }
        }

        override fun onDescriptorWrite(
            gatt: BluetoothGatt,
            descriptor: BluetoothGattDescriptor,
            status: Int
        ) {
            Log.d("BleManager", "CCCD write result status=$status")
            markReady()
        }

        // API 33+ signature
        override fun onCharacteristicChanged(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray
        ) {
            handleHudCommand(value)
        }

        // Legacy signature (API < 33)
        @Suppress("DEPRECATION")
        override fun onCharacteristicChanged(
            gatt: BluetoothGatt?,
            characteristic: BluetoothGattCharacteristic?
        ) {
            val v = characteristic?.value ?: return
            handleHudCommand(v)
        }

        override fun onCharacteristicWrite(gatt: BluetoothGatt?, characteristic: BluetoothGattCharacteristic?, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS) {
                isWriting = false
                if (writeQueue.isEmpty()) {
                    Log.d("BleManager", "--- Full message sent successfully ---")
                } else {
                    writeNextFromQueue()
                }
            } else {
                Log.e("BleManager", "Write failed with status: $status")
                writeQueue.clear()
                isWriting = false
            }
        }
    }

    private fun hasConnectPermission(): Boolean =
        ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) ==
            PackageManager.PERMISSION_GRANTED

    /** Idempotent: CCCD write callback and fallback both funnel through here. */
    private fun markReady() {
        if (_isReady.value) return
        _isReady.value = true
        // Sync the phone's current day/night mode as soon as the link is
        // usable (HUD reboot / reconnect).
        lastDarkTheme?.let { sendTheme(it) }
        lastTime?.let { sendTime(it) }
    }

    // A few stacks deliver BOTH onCharacteristicChanged overloads for one
    // notification. Executing NHC|P twice would toggle play/pause straight
    // back, so collapse identical commands arriving within 250 ms.
    @Volatile private var lastHudCmd: String? = null
    @Volatile private var lastHudCmdAt: Long = 0L

    /** Parse an NHC|P / NHC|N / NHC|B command from the HUD. */
    private fun handleHudCommand(value: ByteArray) {
        val text = value.toString(Charsets.UTF_8).trim()
        if (!text.startsWith("NHC|")) return
        val now = System.currentTimeMillis()
        if (text == lastHudCmd && now - lastHudCmdAt < 250) {
            Log.d("BleManager", "duplicate HUD command ignored: $text")
            return
        }
        lastHudCmd = text
        lastHudCmdAt = now
        when (text.removePrefix("NHC|")) {
            "P" -> mediaControl.playPause()
            "N" -> mediaControl.next()
            "B" -> mediaControl.previous()
            else -> Log.w("BleManager", "Unknown HUD command: $text")
        }
        Log.d("BleManager", "HUD command <- $text")
    }

    /**
     * Send the NH2 navigation payload. The firmware reassembles with a fixed
     * 128-byte stride.
     */
    fun sendNavigation(payload: String) {
        if (!_isReady.value) {
            Log.w("BleManager", "sendNavigation called but BLE is not ready. Connect first.")
            return
        }
        enqueueChunks(payload.toByteArray(Charsets.UTF_8), 128)
    }

    /**
     * Mirror the phone's system dark/light setting to the HUD. Uses an
     * independent command (not the NH2 nav payload) so it also works while the
     * HUD is on its standby screen. The value is cached and replayed
     * automatically once BLE becomes ready.
     */
    fun sendTheme(dark: Boolean) {
        lastDarkTheme = dark
        if (!_isReady.value) {
            Log.d("BleManager", "Theme($dark) cached; BLE not ready yet.")
            return
        }
        val command = "NHT|${if (dark) 1 else 0}\n"
        enqueueChunks(command.toByteArray(Charsets.UTF_8), 128)
    }

    /**
     * Push the phone's wall clock to the HUD as NHM|HH:MM. Independent command
     * like the theme, so it works on every page except music. Cached and
     * replayed once BLE becomes ready.
     */
    fun sendTime(hhmm: String) {
        lastTime = hhmm
        if (!_isReady.value) return
        val command = "NHM|$hhmm\n"
        enqueueChunks(command.toByteArray(Charsets.UTF_8), 128)
    }

    private fun enqueueChunks(data: ByteArray, payloadSize: Int) {
        if (!_isReady.value) {
            Log.w("BleManager", "enqueueChunks called but BLE is not ready. Data will not be sent.")
            return
        }

        val totalChunks = Math.ceil(data.size.toDouble() / payloadSize).toInt()

        if (totalChunks > 255) {
            Log.e("BleManager", "Data is too large for this packet format.")
            return
        }

        val dataChunks = data.asSequence().chunked(payloadSize).toList()

        for ((index, chunk) in dataChunks.withIndex()) {
            val packet = ByteArray(2 + chunk.size)
            packet[0] = index.toByte()
            packet[1] = totalChunks.toByte()
            System.arraycopy(chunk.toByteArray(), 0, packet, 2, chunk.size)
            writeQueue.add(packet)
        }

        if (!isWriting) {
            writeNextFromQueue()
        }
    }

    private fun writeNextFromQueue() {
        if (writeQueue.isNotEmpty() && !isWriting) {
            val characteristic = navHudCharacteristic ?: return

            isWriting = true
            val packet = writeQueue.poll()!!
            characteristic.value = packet
            characteristic.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT

            val chunkNum = packet[0].toInt() and 0xFF
            val totalChunks = packet[1].toInt() and 0xFF
            Log.d("BLEsender", "Sending packet ${chunkNum + 1}/$totalChunks. Size: ${packet.size} bytes.")

            if (ActivityCompat.checkSelfPermission(context, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED) {
                gatt?.writeCharacteristic(characteristic)
            }
        }
    }

    companion object {
        val SERVICE_UUID = UUID.fromString("4fafc201-1fb5-459e-8fcc-c2d9c331914b")
        val CHARACTERISTIC_UUID = UUID.fromString("beb5483e-abe1-4688-b7f5-ea07361b26a8")
        // Uplink: HUD notifies the phone with NHC music commands.
        val TX_CHARACTERISTIC_UUID = UUID.fromString("beb5483e-abe1-4688-b7f5-ea07361b26a9")
        val CCCD_UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")
    }
}
