package com.example.organplayer

import android.media.midi.MidiDevice

/** Kotlin face of the native engine (liborgan.so). */
object Engine {
    init { System.loadLibrary("organ") }

    fun start(): Boolean = nativeStart()
    fun stop() = nativeStop()

    fun noteOn(note: Int, velocity: Int) = nativeNoteOn(note, velocity)
    fun noteOff(note: Int) = nativeNoteOff(note)

    /** Buffer size = n bursts. Returns the buffer size in frames (0 if audio is not running). */
    fun setBursts(n: Int): Int = nativeSetBursts(n)

    fun stats(): String = nativeStats()
    fun resetStats() = nativeResetStats()

    fun midiAttach(device: MidiDevice, id: Int): Boolean = nativeMidiAttach(device, id)
    fun midiDetach(id: Int) = nativeMidiDetach(id)

    private external fun nativeStart(): Boolean
    private external fun nativeStop()
    private external fun nativeNoteOn(note: Int, velocity: Int)
    private external fun nativeNoteOff(note: Int)
    private external fun nativeSetBursts(n: Int): Int
    private external fun nativeStats(): String
    private external fun nativeResetStats()
    private external fun nativeMidiAttach(device: MidiDevice, id: Int): Boolean
    private external fun nativeMidiDetach(id: Int)
}
