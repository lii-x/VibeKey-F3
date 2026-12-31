package com.vibekey.f3.core.ble

import com.vibekey.f3.core.protocol.DeviceInfo
import kotlinx.coroutines.flow.StateFlow

data class ScannedDevice(
    val name: String,
    val address: String,
    val rssi: Int,
    /** Device is already paired with this phone (shown without scanning). */
    val bonded: Boolean = false,
    /** Device is currently connected to this phone via GATT (API 31+). */
    val connected: Boolean = false,
    /** Device address this app connected to successfully last time. */
    val lastUsed: Boolean = false,
)

sealed interface BleConnectionState {
    data object Disconnected : BleConnectionState
    data object Scanning : BleConnectionState
    data class Connecting(val name: String) : BleConnectionState
    data class Connected(val name: String, val address: String, val mtu: Int) : BleConnectionState
    data class Error(val message: String) : BleConnectionState
}

interface BleTransport {
    fun connectionState(): StateFlow<BleConnectionState>

    /**
     * Devices the phone already knows about without a BLE scan: currently connected GATT
     * devices (Android 12+), the last successfully used address, and VibeKey devices bonded
     * in system Bluetooth settings. Used to connect directly when advertising cannot be seen.
     */
    fun knownDevices(): List<ScannedDevice> = emptyList()

    suspend fun scan(timeoutMs: Long = 5000L): Result<List<ScannedDevice>>
    suspend fun connect(address: String, displayName: String): Result<Unit>
    suspend fun disconnect()
    suspend fun readInfo(): Result<DeviceInfo>
    suspend fun readConfig(slot: Int): Result<ByteArray>
    suspend fun writeConfig(slot: Int, payload: ByteArray): Result<Int>
    suspend fun resetSlot(slot: Int): Result<Int>

    /** CMD_TP_GET (0x09): returns a 176-byte per-card touchpad profile. */
    suspend fun readTpProfile(slot: Int, card: Int): Result<ByteArray> =
        Result.failure(BleException("当前传输不支持读取每卡触摸板参数"))

    /** CMD_TP_SET (0x0A): payload = [card][176-byte profile]; returns device status byte. */
    suspend fun writeTpProfile(slot: Int, payload: ByteArray): Result<Int> =
        Result.failure(BleException("当前传输不支持写入每卡触摸板参数"))
}

class BleException(message: String) : Exception(message)