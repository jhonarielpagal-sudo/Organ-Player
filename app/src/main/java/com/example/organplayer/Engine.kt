package com.example.organplayer

import android.content.res.AssetManager
import android.media.midi.MidiDevice

/** Kotlin face of the native engine (liborgan.so). */
object Engine {
    init { System.loadLibrary("organ") }

    // ----- audio stream -----
    fun start(): Boolean = nativeStart()
    fun stop() = nativeStop()
    /** Buffer size = n bursts. Returns the buffer size in frames (0 if audio is not running). */
    fun setBursts(n: Int): Int = nativeSetBursts(n)
    fun stats(): String = nativeStats()
    fun resetStats() = nativeResetStats()

    // ----- organ definition (only while the audio stream is stopped) -----
    fun clearOrgan() = nativeClearOrgan()
    fun setStop(index: Int, division: Int, tremulant: Boolean,
                sampleIds: IntArray, gains: FloatArray, cents: FloatArray): Boolean =
        nativeSetStop(index, division, tremulant, sampleIds, gains, cents)
    fun setTremParams(periodMs: Float, depthPct: Float) = nativeSetTremParams(periodMs, depthPct)

    // ----- sample loading (runs on native worker threads) -----
    fun loadSamples(assets: AssetManager, paths: Array<String>) = nativeLoadSamples(assets, paths)
    fun loadDone(): Int = nativeLoadDone()
    fun loadTotal(): Int = nativeLoadTotal()
    fun loadFailed(): Int = nativeLoadFailed()
    fun loadFinished(): Boolean = nativeLoadFinished()
    fun loadedMb(): Long = nativeLoadedKb() / 1024
    fun loadError(): String = nativeLoadError()

    // ----- playing -----
    /** division: 0 = Pedal, 1 = Great, 2 = Swell */
    fun key(division: Int, note: Int, on: Boolean) = nativeKey(division, note, on)
    fun allOff() = nativeAllOff()
    fun setStopOn(index: Int, on: Boolean) = nativeSetStopOn(index, on)
    fun setTremulant(on: Boolean) = nativeSetTremulant(on)
    fun setMaster(volume: Float) = nativeSetMaster(volume)
    fun setChannelDivision(channel: Int, division: Int) = nativeSetChannelDivision(channel, division)

    // ----- USB MIDI -----
    fun midiAttach(device: MidiDevice, id: Int): Boolean = nativeMidiAttach(device, id)
    fun midiDetach(id: Int) = nativeMidiDetach(id)

    private external fun nativeStart(): Boolean
    private external fun nativeStop()
    private external fun nativeSetBursts(n: Int): Int
    private external fun nativeStats(): String
    private external fun nativeResetStats()
    private external fun nativeClearOrgan()
    private external fun nativeSetStop(index: Int, division: Int, tremulant: Boolean,
                                       sampleIds: IntArray, gains: FloatArray, cents: FloatArray): Boolean
    private external fun nativeSetTremParams(periodMs: Float, depthPct: Float)
    private external fun nativeLoadSamples(assets: AssetManager, paths: Array<String>)
    private external fun nativeLoadDone(): Int
    private external fun nativeLoadTotal(): Int
    private external fun nativeLoadFailed(): Int
    private external fun nativeLoadFinished(): Boolean
    private external fun nativeLoadedKb(): Long
    private external fun nativeLoadError(): String
    private external fun nativeKey(division: Int, note: Int, on: Boolean)
    private external fun nativeAllOff()
    private external fun nativeSetStopOn(index: Int, on: Boolean)
    private external fun nativeSetTremulant(on: Boolean)
    private external fun nativeSetMaster(volume: Float)
    private external fun nativeSetChannelDivision(channel: Int, division: Int)
    private external fun nativeMidiAttach(device: MidiDevice, id: Int): Boolean
    private external fun nativeMidiDetach(id: Int)
}
