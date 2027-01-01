package com.vibekey.f3.core.ble

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.BluetoothStatusCodes
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanResult
import android.content.Context
import android.os.Build
import android.util.Log
import com.vibekey.f3.core.ota.OtaProtocol
import com.vibekey.f3.core.protocol.ConfProtocol
import com.vibekey.f3.core.protocol.DeviceInfo
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger

@SuppressLint("MissingPermission")
class AndroidBleClient(context: Context) : BleTransport {
    private val appContext = context.applicationContext
    private val manager = appContext.getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager
    private val adapter: BluetoothAdapter? get() = manager?.adapter
    private val prefs = appContext.getSharedPreferences("vibekey_ble", Context.MODE_PRIVATE)
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val commandMutex = Mutex()
    private val notifyLock = Any()

    private val _state = MutableStateFlow<BleConnectionState>(BleConnectionState.Disconnected)
    override fun connectionState(): StateFlow<BleConnectionState> = _state

    @Volatile private var gatt: BluetoothGatt? = null
    @Volatile private var writeChar: BluetoothGattCharacteristic? = null
    @Volatile private var notifyChar: BluetoothGattCharacteristic? = null
    @Volatile private var negotiatedMtu: Int = 23

    @Volatile private var connectionDeferred: CompletableDeferred<Boolean>? = null
    @Volatile private var discoverDeferred: CompletableDeferred<Boolean>? = null
    @Volatile private var mtuDeferred: CompletableDeferred<Boolean>? = null
    @Volatile private var writeDeferred: CompletableDeferred<Boolean>? = null
    @Volatile private var descriptorWriteDeferred: CompletableDeferred<Boolean>? = null

    private val notifyBuffer = ByteArrayOutputStream()
    @Volatile private var notifyDeferred: CompletableDeferred<ByteArray>? = null
    @Volatile private var notifyExpectedLen: Int = ConfProtocol.READ_LEN_CURRENT
    private var notifyQuietJob: Job? = null

    // ---- BLE OTA (GATT 0xFF10) ----
    @Volatile private var otaCtrlChar: BluetoothGattCharacteristic? = null
    @Volatile private var otaDataChar: BluetoothGattCharacteristic? = null
    @Volatile private var otaActive: Boolean = false
    @Volatile private var otaLinkLost: Boolean = false
    @Volatile private var otaCancelRequested: Boolean = false
    private val otaEvents = LinkedBlockingQueue<ByteArray>()

    override fun knownDevices(): List<ScannedDevice> {
        val a = adapter ?: return emptyList()
        if (!a.isEnabled) return emptyList()
        val lastAddress = prefs.getString(KEY_LAST_ADDRESS, null)
        val lastName = prefs.getString(KEY_LAST_NAME, null)
        val result = LinkedHashMap<String, ScannedDevice>()

        // 1) Devices this phone already holds a GATT connection to (Android 12+).
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                val connected = manager?.getConnectedDevices(BluetoothProfile.GATT).orEmpty()
                Log.i(TAG, "known: GATT connected=${connected.map { safeAddress(it) }}")
                for (d in connected) {
                    val address = safeAddress(d) ?: continue
                    val name = safeName(d) ?: (if (address == lastAddress) lastName else null) ?: continue
                    if (!isVibeKeyName(name)) continue
                    result[address] = ScannedDevice(
                        name = name,
                        address = address,
                        rssi = 0,
                        bonded = true,
                        connected = true,
                        lastUsed = address == lastAddress,
                    )
                }
            } catch (t: Throwable) {
                Log.w(TAG, "known: getConnectedDevices failed: ${t.message}")
            }
        }

        // 2) Devices paired in system Bluetooth settings. A connected BLE HID keyboard stops
        // advertising, so scanning finds nothing; the bonded list still has its address.
        val bonded = try {
            a.bondedDevices.orEmpty()
        } catch (t: Throwable) {
            Log.w(TAG, "known: bondedDevices failed: ${t.message}")
            emptySet<BluetoothDevice>()
        }
        val bondedInfo = bonded.mapNotNull { d ->
            val address = safeAddress(d) ?: return@mapNotNull null
            val name = safeName(d) ?: return@mapNotNull null
            Triple(address, name, d)
        }
        Log.i(TAG, "known: bonded=${bondedInfo.map { "${it.second}@${it.first}" }}")
        for ((address, name, _) in bondedInfo) {
            if (!isVibeKeyName(name)) continue
            // Skip placeholder/zero MAC entries left by firmware test modes.
            if (address.startsWith("00:00:00:00:")) continue
            val existing = result[address]
            if (existing != null) {
                result[address] = existing.copy(bonded = true, lastUsed = existing.lastUsed || address == lastAddress)
            } else {
                result[address] = ScannedDevice(
                    name = name,
                    address = address,
                    rssi = 0,
                    bonded = true,
                    connected = false,
                    lastUsed = address == lastAddress,
                )
            }
        }

        // Last successfully used address may be missing from bondedDevices right after unpair;
        // only surface it if we can still resolve it as a local Bluetooth address.
        if (lastAddress != null && lastAddress !in result) {
            try {
                a.getRemoteDevice(lastAddress)
                result[lastAddress] = ScannedDevice(
                    name = lastName?.takeIf { it.isNotBlank() } ?: "VibeKey-F3",
                    address = lastAddress,
                    rssi = 0,
                    bonded = false,
                    connected = false,
                    lastUsed = true,
                )
            } catch (_: Throwable) {
            }
        }

        // Order: last used first, then other connected/bonded devices.
        return result.values.sortedWith(
            compareByDescending<ScannedDevice> { it.lastUsed }
                .thenByDescending { it.connected }
                .thenByDescending { it.bonded }
        )
    }

    private fun safeAddress(d: BluetoothDevice): String? = try {
        d.address
    } catch (_: Throwable) {
        null
    }

    private fun safeName(d: BluetoothDevice): String? = try {
        d.name?.takeIf { it.isNotBlank() } ?: if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            d.alias?.takeIf { it.isNotBlank() }
        } else {
            null
        }
    } catch (_: Throwable) {
        null
    }

    private fun isVibeKeyName(name: String): Boolean = name.contains("VibeKey", ignoreCase = true)

    override suspend fun scan(timeoutMs: Long): Result<List<ScannedDevice>> = runCatching {
        val a = adapter ?: throw BleException("此设备不支持蓝牙")
        if (!a.isEnabled) throw BleException("请先打开手机蓝牙")
        val scanner = a.bluetoothLeScanner ?: throw BleException("BLE 扫描器不可用")
        val found = ConcurrentHashMap<String, ScannedDevice>()
        val scanErrorCode = AtomicInteger(0)
        val callback = object : ScanCallback() {
            override fun onScanResult(callbackType: Int, result: ScanResult?) {
                val r = result ?: return
                val address = try {
                    r.device.address
                } catch (_: Throwable) {
                    "unknown"
                }
                val recordName = try {
                    r.scanRecord?.deviceName
                } catch (_: Throwable) {
                    null
                }
                val deviceName = try {
                    r.device?.name
                } catch (_: Throwable) {
                    null
                }
                val name = recordName?.takeIf { it.isNotBlank() } ?: deviceName?.takeIf { it.isNotBlank() }
                Log.d(TAG, "scanResult addr=$address name=$name recordName=$recordName deviceName=$deviceName rssi=${r.rssi}")
                if (name == null) return
                found[address] = ScannedDevice(name = name, address = address, rssi = r.rssi)
            }

            override fun onScanFailed(errorCode: Int) {
                Log.w(TAG, "BLE scan failed errorCode=$errorCode")
                scanErrorCode.set(errorCode)
            }
        }
        _state.value = BleConnectionState.Scanning
        try {
            startScanLogged(scanner, callback)
            delay(timeoutMs)
        } finally {
            try {
                scanner.stopScan(callback)
            } catch (_: Throwable) {
            }
            if (gatt == null) _state.value = BleConnectionState.Disconnected
        }
        val err = scanErrorCode.get()
        if (found.isEmpty() && err != 0) {
            throw BleException("BLE 扫描失败（错误码 $err）")
        }
        Log.i(TAG, "BLE scan done: ${found.size} named device(s)")
        found.values.sortedWith(
            compareByDescending<ScannedDevice> { it.name.contains("VibeKey", ignoreCase = true) }
                .thenByDescending { it.rssi }
        )
    }

    private fun startScanLogged(scanner: android.bluetooth.le.BluetoothLeScanner, callback: ScanCallback) {
        try {
            scanner.startScan(callback)
            Log.i(TAG, "BLE startScan ok")
        } catch (t: Throwable) {
            Log.e(TAG, "BLE startScan failed", t)
            throw if (t is BleException) t else BleException("启动 BLE 扫描失败：${t.message ?: "未知错误"}")
        }
    }

    override suspend fun connect(address: String, displayName: String): Result<Unit> = runCatching {
        val a = adapter ?: throw BleException("此设备不支持蓝牙")
        if (!a.isEnabled) throw BleException("请先打开手机蓝牙")
        closeGatt()
        _state.value = BleConnectionState.Connecting(displayName)
        try {
            val device = try {
                a.getRemoteDevice(address)
            } catch (e: IllegalArgumentException) {
                throw BleException("设备地址无效")
            }
            val connected = CompletableDeferred<Boolean>()
            connectionDeferred = connected
            val callback = createGattCallback()
            gatt = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                device.connectGatt(appContext, false, callback, BluetoothDevice.TRANSPORT_LE)
            } else {
                device.connectGatt(appContext, false, callback)
            }
            val g = gatt ?: throw BleException("无法创建 GATT 连接")
            val ok = withTimeoutOrNull(10_000L) { connected.await() }
                ?: throw BleException("连接超时")
            if (!ok) throw BleException("GATT 连接失败")
            delay(150L)

            val servicesOk = discoverServices(g)
            if (!servicesOk) throw BleException("发现 GATT 服务失败")

            val mtuOk = negotiateMtu(g)
            if (!mtuOk || negotiatedMtu < ConfProtocol.MIN_ATT_MTU) {
                throw BleException("BLE MTU 仅 $negotiatedMtu，需要至少 ${ConfProtocol.MIN_ATT_MTU}；当前手机无法安全读写配置")
            }

            val service = g.getService(SERVICE_UUID) ?: throw BleException("设备未提供 0xFF00 配置服务")
            val wc = service.getCharacteristic(CHAR_WRITE_UUID) ?: throw BleException("未找到配置写入特征 0xFF03")
            val nc = service.getCharacteristic(CHAR_NOTIFY_UUID) ?: throw BleException("未找到配置通知特征 0xFF04")
            writeChar = wc
            notifyChar = nc

            val notifyOk = enableNotifications(g, nc)
            if (!notifyOk) throw BleException("开启配置通知失败")

            prefs.edit().putString(KEY_LAST_ADDRESS, address).putString(KEY_LAST_NAME, displayName).apply()
            _state.value = BleConnectionState.Connected(displayName, address, negotiatedMtu)
        } catch (t: Throwable) {
            closeGatt()
            val msg = when (t) {
                is SecurityException -> "缺少附近设备权限"
                else -> t.message ?: "连接失败"
            }
            _state.value = BleConnectionState.Error(msg)
            throw if (t is BleException) t else BleException(msg)
        }
    }

    override suspend fun disconnect() {
        closeGatt()
        _state.value = BleConnectionState.Disconnected
    }

    override suspend fun readInfo(): Result<DeviceInfo> = runCatching {
        val resp = sendCommand(ConfProtocol.buildInfoFrame(), 5000L)
        ConfProtocol.parseInfo(resp)
    }

    override suspend fun readConfig(slot: Int): Result<ByteArray> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        sendCommand(ConfProtocol.buildReadFrame(slot), 5000L)
    }

    override suspend fun writeConfig(slot: Int, payload: ByteArray): Result<Int> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        val mtuLimit = negotiatedMtu - 3
        var body = payload
        if (ConfProtocol.HEADER_SIZE + body.size > mtuLimit &&
            body.size > ConfProtocol.WRITE_PAYLOAD_LEN_LEGACY
        ) {
            // Low MTU cannot carry the 502-byte full frame: fall back to the legacy 330-byte
            // payload. Per-card touchpad profiles were already written via CMD_TP_SET.
            body = payload.copyOf(ConfProtocol.WRITE_PAYLOAD_LEN_LEGACY)
        }
        val frame = ConfProtocol.buildWriteFrame(slot, body)
        val resp = sendCommand(frame, 5000L, completeLen = 1)
        ConfProtocol.parseStatus(resp)
    }

    override suspend fun resetSlot(slot: Int): Result<Int> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        val resp = sendCommand(ConfProtocol.buildResetFrame(slot), 5000L, completeLen = 1)
        ConfProtocol.parseStatus(resp)
    }

    override suspend fun readTpProfile(slot: Int, card: Int): Result<ByteArray> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        require(card in 0 until ConfProtocol.TP_CARD_COUNT) { "卡片编号无效" }
        sendCommand(ConfProtocol.buildTpGetFrame(slot, card), 3000L, completeLen = ConfProtocol.TP_PROFILE_LEN)
    }

    override suspend fun writeTpProfile(slot: Int, payload: ByteArray): Result<Int> = runCatching {
        require(slot in 0..3) { "槽位必须是 1–3 或 USB" }
        val resp = sendCommand(ConfProtocol.buildTpSetFrame(slot, payload), 3000L, completeLen = 1)
        ConfProtocol.parseStatus(resp)
    }

    private suspend fun sendCommand(
        frame: ByteArray,
        timeoutMs: Long,
        completeLen: Int = ConfProtocol.READ_LEN_CURRENT,
    ): ByteArray {
        val mtu = negotiatedMtu
        if (frame.size > mtu - 3) {
            throw BleException("配置帧 ${frame.size}B 超过当前 MTU($mtu) 可写长度，请重新连接")
        }
        return commandMutex.withLock {
            val g = gatt ?: throw BleException("设备未连接")
            val wc = writeChar ?: throw BleException("配置写入特征未就绪")
            val deferred = CompletableDeferred<ByteArray>()
            synchronized(notifyLock) {
                notifyQuietJob?.cancel()
                notifyQuietJob = null
                notifyBuffer.reset()
                notifyExpectedLen = completeLen
                notifyDeferred = deferred
            }
            try {
                val written = writeCharacteristicValue(g, wc, frame)
                if (!written) throw BleException("配置命令写入失败")
                val resp = withTimeoutOrNull(timeoutMs) { deferred.await() }
                    ?: throw BleException("等待设备响应超时")
                if (resp.isEmpty()) throw BleException("设备返回空响应")
                resp
            } finally {
                synchronized(notifyLock) {
                    if (notifyDeferred === deferred) {
                        notifyDeferred = null
                        notifyQuietJob?.cancel()
                        notifyQuietJob = null
                    }
                }
            }
        }
    }

    private suspend fun discoverServices(g: BluetoothGatt): Boolean {
        val d = CompletableDeferred<Boolean>()
        discoverDeferred = d
        if (!g.discoverServices()) return false
        return withTimeoutOrNull(5000L) { d.await() } ?: false
    }

    private suspend fun negotiateMtu(g: BluetoothGatt): Boolean {
        val d = CompletableDeferred<Boolean>()
        mtuDeferred = d
        if (!g.requestMtu(REQUEST_MTU)) return false
        return withTimeoutOrNull(5000L) { d.await() } ?: false
    }

    private suspend fun writeCharacteristicValue(
        g: BluetoothGatt,
        c: BluetoothGattCharacteristic,
        value: ByteArray,
    ): Boolean {
        val d = CompletableDeferred<Boolean>()
        writeDeferred = d
        val started = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeCharacteristic(c, value, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT) ==
                BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            run {
                c.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
                c.value = value
                g.writeCharacteristic(c)
            }
        }
        if (!started) {
            writeDeferred = null
            return false
        }
        return withTimeoutOrNull(3000L) { d.await() } ?: false
    }

    private suspend fun enableNotifications(g: BluetoothGatt, c: BluetoothGattCharacteristic): Boolean {
        if (!g.setCharacteristicNotification(c, true)) return false
        val cccd = c.getDescriptor(CCCD_UUID) ?: return false
        val d = CompletableDeferred<Boolean>()
        descriptorWriteDeferred = d
        val value = byteArrayOf(0x01, 0x00)
        val started = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeDescriptor(cccd, value) == BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            run {
                cccd.value = value
                g.writeDescriptor(cccd)
            }
        }
        if (!started) return false
        return withTimeoutOrNull(3000L) { d.await() } ?: false
    }

    private fun createGattCallback(): BluetoothGattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                if (g === gatt) connectionDeferred?.complete(true)
                return
            }
            if (newState == BluetoothProfile.STATE_DISCONNECTED || status != BluetoothGatt.GATT_SUCCESS) {
                // Ignore late callbacks from a GATT instance we already closed/replaced.
                if (g !== gatt) return
                if (otaActive) otaLinkLost = true
                connectionDeferred?.takeIf { !it.isCompleted }?.complete(false)
                failPendingOperations()
                val current = _state.value
                if (current is BleConnectionState.Connected) {
                    _state.value = BleConnectionState.Disconnected
                } else if (current is BleConnectionState.Connecting) {
                    _state.value = BleConnectionState.Error("连接已断开（status=$status）")
                }
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            discoverDeferred?.complete(status == BluetoothGatt.GATT_SUCCESS)
            discoverDeferred = null
        }

        override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS) negotiatedMtu = mtu
            mtuDeferred?.complete(status == BluetoothGatt.GATT_SUCCESS)
            mtuDeferred = null
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
            if (c.uuid == CHAR_WRITE_UUID || c.uuid == OTA_CTRL_UUID || c.uuid == OTA_DATA_UUID) {
                writeDeferred?.complete(status == BluetoothGatt.GATT_SUCCESS)
                writeDeferred = null
            }
        }

        override fun onDescriptorWrite(g: BluetoothGatt, d: BluetoothGattDescriptor, status: Int) {
            if (d.uuid == CCCD_UUID) {
                descriptorWriteDeferred?.complete(status == BluetoothGatt.GATT_SUCCESS)
                descriptorWriteDeferred = null
            }
        }

        override fun onCharacteristicChanged(
            g: BluetoothGatt,
            c: BluetoothGattCharacteristic,
            value: ByteArray,
        ) {
            if (c.uuid == CHAR_NOTIFY_UUID) {
                handleNotification(value)
            } else if (c.uuid == OTA_CTRL_UUID) {
                otaEvents.offer(value.copyOf())
            }
        }

        @Deprecated("Used on Android 12 and below")
        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) {
                @Suppress("DEPRECATION")
                val value = c.value ?: ByteArray(0)
                if (c.uuid == CHAR_NOTIFY_UUID) handleNotification(value)
                else if (c.uuid == OTA_CTRL_UUID) otaEvents.offer(value.copyOf())
            }
        }
    }

    private fun handleNotification(value: ByteArray) {
        synchronized(notifyLock) {
            val pending = notifyDeferred ?: return
            notifyBuffer.write(value)
            val endsWithNewline = value.isNotEmpty() && value.last() == '\n'.code.toByte()
            if (notifyBuffer.size() >= notifyExpectedLen || endsWithNewline) {
                notifyQuietJob?.cancel()
                notifyQuietJob = null
                val out = notifyBuffer.toByteArray()
                notifyBuffer.reset()
                notifyDeferred = null
                pending.complete(out)
                return
            }
            notifyQuietJob?.cancel()
            notifyQuietJob = scope.launch {
                delay(NOTIFY_QUIET_MS)
                synchronized(notifyLock) {
                    if (notifyDeferred === pending) {
                        val out = notifyBuffer.toByteArray()
                        notifyBuffer.reset()
                        notifyDeferred = null
                        pending.complete(out)
                    }
                }
            }
        }
    }

    /** Requests cancellation of an in-flight BLE OTA; the transfer loop sends ABORT and stops. */
    fun cancelOta() {
        otaCancelRequested = true
    }

    /**
     * BLE OTA over GATT 0xFF10, matching web js/22-ota-ble.js:
     * START -> ACK(windowEnd/chunkMax) -> data frames under credit window -> DONE -> device
     * reboots -> reconnect and verify INFO. [fw] is the raw .bin body (CRC32 is appended here).
     */
    suspend fun otaUpgrade(
        fw: ByteArray,
        onProgress: (sent: Int, total: Int, stage: String) -> Unit,
    ): Result<DeviceInfo> = runCatching {
        onProgress(0, fw.size, "准备升级…")
        OtaProtocol.validateFirmware(fw)?.let { throw BleException(it) }
        val st = _state.value as? BleConnectionState.Connected
            ?: throw BleException("请先连接设备再升级")
        val address = st.address
        val displayName = st.name
        val (stream, crc) = OtaProtocol.buildStream(fw)
        val total = stream.size
        otaCancelRequested = false
        otaLinkLost = false
        otaEvents.clear()

        withContext(Dispatchers.IO) {
            var transferOk = false
            commandMutex.withLock {
                val g = gatt ?: throw BleException("设备未连接")
                val mtu = negotiatedMtu
                if (mtu < OTA_MIN_MTU) throw BleException("当前蓝牙 MTU($mtu) 过小，无法升级（需要至少 $OTA_MIN_MTU）")
                val svc = g.getService(OTA_SERVICE_UUID)
                    ?: throw BleException("设备未提供 0xFF10 升级服务（固件可能不支持 BLE OTA）")
                val ctrl = svc.getCharacteristic(OTA_CTRL_UUID)
                    ?: throw BleException("未找到 0xFF11 升级控制特征")
                val data = svc.getCharacteristic(OTA_DATA_UUID)
                    ?: throw BleException("未找到 0xFF12 升级数据特征")
                otaCtrlChar = ctrl
                otaDataChar = data
                otaActive = true
                try {
                    if (!enableNotifications(g, ctrl)) throw BleException("开启升级通知失败（请确认设备已配对加密）")
                    if (!writeCharacteristicValue(g, ctrl, OtaProtocol.buildStart(fw.size, crc))) {
                        throw BleException("发送 START 失败（请确认设备已配对且蓝牙链路已加密）")
                    }

                    // Wait for ACK / ERROR (6s).
                    var ack: OtaProtocol.Event.Ack? = null
                    val ackDeadline = System.currentTimeMillis() + 6000L
                    while (ack == null) {
                        if (otaLinkLost || gatt == null) throw BleException("等待设备确认时连接断开")
                        if (otaCancelRequested) {
                            runCatching { writeCharacteristicValue(g, ctrl, byteArrayOf(OtaProtocol.CMD_ABORT.toByte())) }
                            throw BleException("已取消升级")
                        }
                        val left = ackDeadline - System.currentTimeMillis()
                        if (left <= 0) throw BleException("6 秒内没收到设备的 START 确认")
                        val ev = otaEvents.poll(left, TimeUnit.MILLISECONDS) ?: continue
                        when (val e = OtaProtocol.parseEvent(ev)) {
                            is OtaProtocol.Event.Error -> throw BleException("设备拒绝升级：${OtaProtocol.errorName(e.code)}")
                            is OtaProtocol.Event.Ack -> {
                                if (e.status != 0) throw BleException("设备拒绝升级：${OtaProtocol.errorName(e.status)}")
                                ack = e
                            }
                            else -> Unit
                        }
                    }
                    val firstAck = ack ?: throw BleException("未收到升级确认")
                    var windowEnd = firstAck.windowEnd
                    // Frame = 4B offset + payload; must fit ATT MTU and the device chunk cap.
                    val chunk = minOf(firstAck.chunkMax and 0x7FFFFFFC, OTA_MAX_CHUNK, mtu - 7)
                    if (chunk < 4) throw BleException("设备返回的分块大小无效（${firstAck.chunkMax}）")

                    var off = 0
                    var doneStatus: Int? = null
                    var resyncs = 0
                    var idleTries = 0
                    var lastProgress = System.currentTimeMillis()

                    fun handleEvent(ev: ByteArray) {
                        when (val e = OtaProtocol.parseEvent(ev)) {
                            is OtaProtocol.Event.Credit -> {
                                windowEnd = e.windowEnd
                                if (e.state == 0 && off < total && doneStatus == null) {
                                    throw BleException("设备升级会话已提前结束（已发送 $off/$total）")
                                }
                            }
                            is OtaProtocol.Event.Resync -> {
                                resyncs++
                                if (resyncs > 200) throw BleException("设备要求重传次数过多")
                                if (e.expected in 0..off) off = e.expected
                            }
                            is OtaProtocol.Event.Done -> doneStatus = e.status
                            is OtaProtocol.Event.Error -> throw BleException("设备报错：${OtaProtocol.errorName(e.code)}")
                            else -> Unit
                        }
                    }

                    onProgress(0, total, "正在升级 · 0%")
                    while (doneStatus == null) {
                        if (otaCancelRequested) {
                            runCatching { writeCharacteristicValue(g, ctrl, byteArrayOf(OtaProtocol.CMD_ABORT.toByte())) }
                            throw BleException("已取消升级")
                        }
                        if (otaLinkLost || gatt == null) {
                            throw BleException("升级过程中连接断开（已发送 $off/$total）")
                        }
                        while (true) {
                            val ev = otaEvents.poll() ?: break
                            handleEvent(ev)
                        }
                        if (doneStatus != null) break

                        while (off < total && off < windowEnd) {
                            if (otaCancelRequested) {
                                runCatching { writeCharacteristicValue(g, ctrl, byteArrayOf(OtaProtocol.CMD_ABORT.toByte())) }
                                throw BleException("已取消升级")
                            }
                            val plen = minOf(chunk, total - off, windowEnd - off)
                            if (plen <= 0) break
                            val frame = OtaProtocol.buildDataFrame(stream, off, plen)
                            var ok = false
                            var lastErr: String? = null
                            for (attempt in 0 until 5) {
                                try {
                                    if (writeOtaData(g, data, frame)) {
                                        ok = true
                                        break
                                    }
                                    lastErr = "GATT 忙"
                                } catch (t: Throwable) {
                                    lastErr = t.message
                                }
                                delay(10)
                            }
                            if (!ok) throw BleException("写入升级数据失败（offset=$off）：${lastErr ?: "未知错误"}")
                            off += plen
                            lastProgress = System.currentTimeMillis()
                            idleTries = 0
                            onProgress(off, total, "正在升级 · ${(off * 100L / total).toInt()}%")
                            while (true) {
                                val ev = otaEvents.poll() ?: break
                                handleEvent(ev)
                            }
                            delay(2)
                        }
                        if (doneStatus != null) break
                        if (off >= total) {
                            // All bytes sent; wait for final CRC check and DONE.
                            val ev = otaEvents.poll(3000L, TimeUnit.MILLISECONDS)
                            if (ev != null) {
                                handleEvent(ev)
                                continue
                            }
                        } else {
                            val ev = otaEvents.poll(2000L, TimeUnit.MILLISECONDS)
                            if (ev != null) {
                                handleEvent(ev)
                                continue
                            }
                        }
                        if (System.currentTimeMillis() - lastProgress > 8000L) {
                            idleTries++
                            if (idleTries >= 3) throw BleException("升级长时间无进展（已发送 $off/$total）")
                            if (!writeCharacteristicValue(g, ctrl, byteArrayOf(OtaProtocol.CMD_GET_STATE.toByte()))) {
                                throw BleException("查询升级状态失败")
                            }
                            lastProgress = System.currentTimeMillis()
                        }
                    }
                    val finalStatus = doneStatus ?: throw BleException("升级未完成")
                    if (finalStatus != 0) throw BleException("升级失败：${OtaProtocol.errorName(finalStatus)}")
                    transferOk = true
                } finally {
                    otaActive = false
                }
            }

            if (!transferOk) throw BleException("升级未完成")
            onProgress(total, total, "升级完成，设备正在重启…")

            // Device resets itself after DONE. Reconnect and verify firmware version via INFO.
            closeGatt()
            _state.value = BleConnectionState.Disconnected
            delay(2500L)
            val deadline = System.currentTimeMillis() + 60_000L
            var lastErr: String? = null
            while (System.currentTimeMillis() < deadline) {
                val conn = connect(address, displayName)
                if (conn.isSuccess) {
                    var info: DeviceInfo? = null
                    repeat(3) {
                        delay(400L)
                        val r = readInfo()
                        if (r.isSuccess) {
                            info = r.getOrNull()
                            return@repeat
                        }
                        lastErr = r.exceptionOrNull()?.message
                    }
                    val okInfo = info
                    if (okInfo != null) {
                        onProgress(total, total, "升级完成 · 固件 ${okInfo.firmware}")
                        return@withContext okInfo
                    }
                } else {
                    lastErr = conn.exceptionOrNull()?.message
                }
                delay(1500L)
            }
            throw BleException("升级已写入，但设备重连超时：${lastErr ?: "请手动重新连接"}")
        }
    }

    private fun writeOtaData(
        g: BluetoothGatt,
        c: BluetoothGattCharacteristic,
        value: ByteArray,
    ): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeCharacteristic(c, value, BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE) ==
                BluetoothStatusCodes.SUCCESS
        } else {
            @Suppress("DEPRECATION")
            run {
                c.writeType = BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE
                c.value = value
                g.writeCharacteristic(c)
            }
        }
    }

    private fun failPendingOperations() {
        connectionDeferred?.takeIf { !it.isCompleted }?.complete(false)
        discoverDeferred?.takeIf { !it.isCompleted }?.complete(false)
        mtuDeferred?.takeIf { !it.isCompleted }?.complete(false)
        writeDeferred?.takeIf { !it.isCompleted }?.complete(false)
        descriptorWriteDeferred?.takeIf { !it.isCompleted }?.complete(false)
        synchronized(notifyLock) {
            notifyDeferred?.takeIf { !it.isCompleted }?.completeExceptionally(IOException("连接已断开"))
            notifyDeferred = null
            notifyQuietJob?.cancel()
            notifyQuietJob = null
        }
    }

    private fun closeGatt() {
        failPendingOperations()
        val g = gatt
        gatt = null
        writeChar = null
        notifyChar = null
        otaCtrlChar = null
        otaDataChar = null
        otaEvents.clear()
        negotiatedMtu = 23
        connectionDeferred = null
        discoverDeferred = null
        mtuDeferred = null
        descriptorWriteDeferred = null
        writeDeferred = null
        if (g != null) {
            try {
                g.disconnect()
            } catch (_: Throwable) {
            }
            try {
                g.close()
            } catch (_: Throwable) {
            }
        }
    }

    companion object {
        private const val TAG = "VibeKeyBle"
        val SERVICE_UUID: UUID = UUID.fromString("0000ff00-0000-1000-8000-00805f9b34fb")
        val CHAR_WRITE_UUID: UUID = UUID.fromString("0000ff03-0000-1000-8000-00805f9b34fb")
        val CHAR_NOTIFY_UUID: UUID = UUID.fromString("0000ff04-0000-1000-8000-00805f9b34fb")
        private val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")
        val OTA_SERVICE_UUID: UUID = UUID.fromString("0000ff10-0000-1000-8000-00805f9b34fb")
        val OTA_CTRL_UUID: UUID = UUID.fromString("0000ff11-0000-1000-8000-00805f9b34fb")
        val OTA_DATA_UUID: UUID = UUID.fromString("0000ff12-0000-1000-8000-00805f9b34fb")
        // 517 covers the full 502-byte config WRITE frame and 512-byte OTA data frames.
        private const val REQUEST_MTU = 517
        private const val OTA_MIN_MTU = 247
        private const val OTA_MAX_CHUNK = 508
        private const val NOTIFY_QUIET_MS = 120L
        private const val KEY_LAST_ADDRESS = "last_address"
        private const val KEY_LAST_NAME = "last_name"
    }
}