package com.vibekey.f3.core.device

import com.vibekey.f3.core.ble.BleConnectionState
import com.vibekey.f3.core.ble.BleTransport
import com.vibekey.f3.core.ble.ScannedDevice
import com.vibekey.f3.core.model.KeyAction
import com.vibekey.f3.core.model.KeyBlock
import com.vibekey.f3.core.model.TpProfile
import com.vibekey.f3.core.protocol.DeviceInfo
import com.vibekey.f3.core.protocol.KeyConfigCodec
import com.vibekey.f3.core.protocol.TestConfigFixtures
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DeviceRepositoryTest {
    private class FakeTransport(
        var readBuffer: ByteArray,
        var writeStatus: Int = 0,
    ) : BleTransport {
        val reads = mutableListOf<Int>()
        val writes = mutableListOf<Pair<Int, ByteArray>>()
        var writeFailure: Exception? = null
        var tpProfiles: MutableMap<Int, ByteArray>? = null
        val tpWrites = mutableListOf<ByteArray>()

        override fun connectionState(): StateFlow<BleConnectionState> =
            MutableStateFlow(BleConnectionState.Disconnected)

        override suspend fun scan(timeoutMs: Long): Result<List<ScannedDevice>> = Result.success(emptyList())

        override suspend fun connect(address: String, displayName: String): Result<Unit> = Result.success(Unit)

        override suspend fun disconnect() = Unit

        override suspend fun readInfo(): Result<DeviceInfo> = Result.success(
            DeviceInfo("VibeKey-F3", "1.3.41", 85, 2, "VibeKey-F3|1.3.41|85|2\n"),
        )

        override suspend fun readConfig(slot: Int): Result<ByteArray> {
            reads += slot
            return Result.success(readBuffer.copyOf())
        }

        override suspend fun writeConfig(slot: Int, payload: ByteArray): Result<Int> {
            writes += slot to payload
            writeFailure?.let { return Result.failure(it) }
            return Result.success(writeStatus)
        }

        override suspend fun resetSlot(slot: Int): Result<Int> = Result.success(0)

        override suspend fun readTpProfile(slot: Int, card: Int): Result<ByteArray> {
            val buf = tpProfiles?.get(card)
                ?: return Result.failure(IllegalStateException("legacy firmware"))
            return Result.success(buf.copyOf())
        }

        override suspend fun writeTpProfile(slot: Int, payload: ByteArray): Result<Int> {
            val store = tpProfiles ?: return Result.failure(IllegalStateException("legacy firmware"))
            tpWrites += payload.copyOf()
            val card = payload[0].toInt() and 0xFF
            store[card] = payload.copyOfRange(1, payload.size)
            return Result.success(0)
        }
    }

    @Test
    fun loadConfig_parsesAndClearsDirtyFlag() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        val repo = DeviceRepository(transport)

        val result = repo.loadConfig(1)

        assertTrue(result.isSuccess)
        assertEquals(1, repo.loadedSlot.value)
        assertFalse(repo.dirty.value)
        assertEquals(0x40, repo.config.value!!.keys[0].modifier)
    }

    @Test
    fun loadConfig_rejectsSlotOutOfRange() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        val repo = DeviceRepository(transport)
        assertTrue(repo.loadConfig(4).isFailure)
        assertTrue(repo.loadConfig(-1).isFailure)
        assertTrue(transport.reads.isEmpty())
    }

    @Test
    fun loadAndSaveConfig_supportUsbSlot3() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        val repo = DeviceRepository(transport)
        val loaded = repo.loadConfig(3)
        assertTrue(loaded.isSuccess)
        assertEquals(listOf(3), transport.reads)
        val working = repo.editConfig(3) { it.sleepMin = 60 }
        val saved = repo.saveConfig(3, working)
        assertTrue("save failed: ${saved.exceptionOrNull()}", saved.isSuccess)
        assertEquals(3, transport.writes.first().first)
        assertEquals(listOf(3, 3), transport.reads) // initial read + write read-back
    }

    @Test
    fun saveConfig_writesThenReadsBackAndClearsDirty() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        val repo = DeviceRepository(transport)
        repo.loadConfig(0).getOrThrow()
        val working = repo.editConfig(0) {
            it.keys[0] = it.keys[0].copy(action = KeyAction.KEYBOARD, modifier = 0x40, keycode = 0x00)
        }
        assertTrue(repo.dirty.value)

        val saved = repo.saveConfig(0, working)

        assertTrue("save failed: ${saved.exceptionOrNull()}", saved.isSuccess)
        assertEquals(1, transport.writes.size)
        assertEquals(0, transport.writes.first().first)
        assertEquals(494, transport.writes.first().second.size)
        assertFalse(repo.dirty.value)
    }

    @Test
    fun saveConfig_validationFailureNeverTouchesDevice() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        val repo = DeviceRepository(transport)
        val bad = repo.editConfig(0) {
            it.lKey[1] = KeyBlock(KeyAction.MOUSE, keycode = 7)
        }

        val result = repo.saveConfig(0, bad)

        assertTrue(result.exceptionOrNull() is ConfigValidationException)
        assertTrue(transport.writes.isEmpty())
        assertTrue(repo.dirty.value)
    }

    @Test
    fun saveConfig_deviceRejectsWrite_keepsDirty() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer(), writeStatus = 1)
        val repo = DeviceRepository(transport)
        val working = repo.editConfig(0) { it.sleepMin = 50 }

        val result = repo.saveConfig(0, working)

        assertTrue(result.isFailure)
        assertTrue(repo.dirty.value)
        assertEquals(1, transport.writes.size)
    }

    @Test
    fun saveConfig_readBackMismatch_keepsDirty() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        val repo = DeviceRepository(transport)
        val working = repo.editConfig(0) { it.sleepMin = 50 }
        // Device ignored the write: read-back still reports the old 60s sleep value.
        val result = repo.saveConfig(0, working)

        val error = result.exceptionOrNull()
        assertTrue("expected ConfigVerificationException but was $error", error is ConfigVerificationException)
        assertTrue((error as ConfigVerificationException).diffs.any { it.contains("sleep_min") })
        assertTrue(repo.dirty.value)
    }

    @Test
    fun saveConfig_transportFailure_isReportedAsFailure() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        transport.writeFailure = java.io.IOException("gatt timeout")
        val repo = DeviceRepository(transport)
        val working = repo.editConfig(0) { it.sleepMin = 50 }

        val result = repo.saveConfig(0, working)

        assertTrue(result.isFailure)
        assertTrue(repo.dirty.value)
    }

    @Test
    fun loadConfig_readsPerCardTpProfilesWhenSupported() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        transport.tpProfiles = (0..6).associateWith { card ->
            val p = TpProfile(travelPct = 40 + card, customPts = mutableListOf(10, 20), customCount = 1)
            KeyConfigCodec.buildTpSetPayload(card, p).copyOfRange(1, 177)
        }.toMutableMap()
        val repo = DeviceRepository(transport)

        val cfg = repo.loadConfig(2).getOrThrow()

        assertEquals(41, cfg.tpProfiles[1].travelPct)
        assertEquals(46, cfg.tpProfiles[6].travelPct)
        assertEquals(listOf(10, 20), cfg.tpProfiles[0].customPts)
        assertEquals(1, cfg.tpProfiles[0].customCount)
        assertTrue(transport.tpWrites.isEmpty())
    }

    @Test
    fun loadConfig_fallsBackToLegacyTpWhenProfilesUnsupported() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        val repo = DeviceRepository(transport)

        val cfg = repo.loadConfig(1).getOrThrow()

        // Legacy whole-slot params in the fixture: travel 50, start 80, duration 300, hidMode 1.
        assertEquals(50, cfg.tpProfiles[0].travelPct)
        assertEquals(80, cfg.tpProfiles[6].startPct)
        assertEquals(300, cfg.tpProfiles[3].durationMs)
    }

    @Test
    fun saveConfig_writesSevenTpProfilesThenFull494BytePayload() = runTest {
        val transport = FakeTransport(TestConfigFixtures.sampleReadBuffer())
        transport.tpProfiles = (0..6).associateWith { card ->
            KeyConfigCodec.buildTpSetPayload(card, TpProfile()).copyOfRange(1, 177)
        }.toMutableMap()
        val repo = DeviceRepository(transport)
        repo.loadConfig(0).getOrThrow()
        val working = repo.editConfig(0) {
            it.tpProfiles[2].travelPct = 68
            it.tpProfiles[2].customPts.addAll(listOf(111, 222))
            it.tpProfiles[2].customCount = 1
        }

        val saved = repo.saveConfig(0, working)

        assertTrue("save failed: ${saved.exceptionOrNull()}", saved.isSuccess)
        assertEquals(7, transport.tpWrites.size)
        assertEquals(177, transport.tpWrites.first().size)
        assertEquals(2, transport.tpWrites[2][0].toInt())
        assertEquals(1, transport.writes.size)
        assertEquals(494, transport.writes.first().second.size)
        assertEquals(68, saved.getOrThrow().tpProfiles[2].travelPct)
    }
}
