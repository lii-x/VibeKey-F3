package com.vibekey.f3

import android.app.Application
import com.vibekey.f3.core.ble.AndroidBleClient
import com.vibekey.f3.core.device.DeviceRepository
import com.vibekey.f3.core.mapping.BindingStore
import com.vibekey.f3.core.mapping.KeyBinding
import com.vibekey.f3.core.voice.VoiceSessionManager
import com.vibekey.f3.trigger.TriggerRouter
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

class VibeKeyApp : Application() {
    lateinit var ble: AndroidBleClient
        private set
    lateinit var repository: DeviceRepository
        private set
    lateinit var voice: VoiceSessionManager
        private set
    lateinit var bindingStore: BindingStore
        private set
    lateinit var triggerRouter: TriggerRouter
        private set

    private val _bindings = MutableStateFlow<Map<String, KeyBinding>>(emptyMap())
    val bindings: StateFlow<Map<String, KeyBinding>> = _bindings.asStateFlow()

    private val _appForeground = MutableStateFlow(false)
    val appForeground: StateFlow<Boolean> = _appForeground.asStateFlow()

    override fun onCreate() {
        super.onCreate()
        ble = AndroidBleClient(this)
        repository = DeviceRepository(ble)
        voice = VoiceSessionManager(this)
        bindingStore = BindingStore(this)
        _bindings.value = bindingStore.load()
        triggerRouter = TriggerRouter(this, voice) { _bindings.value.values }
    }

    fun updateBinding(binding: KeyBinding) = updateBindings(listOf(binding))

    fun updateBindings(bindings: Collection<KeyBinding>) {
        if (bindings.isEmpty()) return
        val updated = LinkedHashMap(_bindings.value)
        for (binding in bindings) updated[binding.specId] = binding
        _bindings.value = updated
        bindingStore.save(updated)
    }

    fun refreshBindings() {
        _bindings.value = bindingStore.load()
    }

    fun setAppForeground(foreground: Boolean) {
        _appForeground.value = foreground
    }
}