package com.example.organplayer

import android.content.Context
import android.media.midi.MidiDevice
import android.media.midi.MidiDeviceInfo
import android.media.midi.MidiManager
import android.os.Handler
import android.os.Looper

/**
 * Finds USB MIDI keyboards (plug and play) and hands each opened device to the native engine.
 * All MIDI parsing and note handling happens in C++ (AMidi), not here.
 */
class MidiHost(context: Context) {
    private val manager = context.getSystemService(Context.MIDI_SERVICE) as MidiManager
    private val handler = Handler(Looper.getMainLooper())
    private val open = HashMap<Int, Pair<MidiDevice, String>>()
    private val pending = HashSet<Int>()

    private val callback = object : MidiManager.DeviceCallback() {
        override fun onDeviceAdded(info: MidiDeviceInfo) = openDevice(info)
        override fun onDeviceRemoved(info: MidiDeviceInfo) = closeDevice(info.id)
    }

    @Suppress("DEPRECATION")
    fun start() {
        manager.registerDeviceCallback(callback, handler)
        manager.devices.forEach { openDevice(it) }      // keyboards that were already plugged in
    }

    fun stop() {
        manager.unregisterDeviceCallback(callback)
        open.keys.toList().forEach { closeDevice(it) }
        pending.clear()
    }

    /** Names of the keyboards that are connected right now. */
    fun names(): List<String> = open.values.map { it.second }

    private fun openDevice(info: MidiDeviceInfo) {
        if (info.outputPortCount == 0 || open.containsKey(info.id) || !pending.add(info.id)) return
        val name = info.properties.getString(MidiDeviceInfo.PROPERTY_NAME) ?: "MIDI device #${info.id}"
        manager.openDevice(info, MidiManager.OnDeviceOpenedListener { device ->
            pending.remove(info.id)
            if (device != null) {
                if (Engine.midiAttach(device, info.id)) open[info.id] = Pair(device, name)
                else device.close()
            }
        }, handler)
    }

    private fun closeDevice(id: Int) {
        val entry = open.remove(id) ?: return
        Engine.midiDetach(id)                            // native first, then close the Java device
        try { entry.first.close() } catch (_: Exception) { }
    }
}
