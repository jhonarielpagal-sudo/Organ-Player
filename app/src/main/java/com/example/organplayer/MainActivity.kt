package com.example.organplayer

import android.app.Activity
import android.graphics.Typeface
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.MotionEvent
import android.view.View
import android.view.WindowManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView

/**
 * v0.1 step 4 - latency test screen: status strip, buffer control and a row of touch keys.
 * Plug in a USB MIDI keyboard, play, and compare the feel at different buffer sizes.
 */
class MainActivity : Activity() {
    private lateinit var status: TextView
    private lateinit var bufLabel: TextView
    private lateinit var midi: MidiHost
    private val ui = Handler(Looper.getMainLooper())
    private var bursts = 2
    private var audioOk = false

    private val tick = object : Runnable {
        override fun run() {
            val names = midi.names()
            val midiLine = if (names.isEmpty()) "MIDI: none (plug in a USB keyboard)"
                           else "MIDI: connected - " + names.joinToString(", ")
            status.text = (if (audioOk) Engine.stats() else "Audio failed to start") + "\n" + midiLine
            ui.postDelayed(this, 250)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        midi = MidiHost(this)
        setContentView(buildUi())
    }

    override fun onStart() {
        super.onStart()
        Engine.setBursts(bursts)
        audioOk = Engine.start()
        midi.start()
        ui.post(tick)
    }

    override fun onStop() {
        ui.removeCallbacks(tick)
        midi.stop()
        Engine.stop()
        super.onStop()
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()

    private fun buildUi(): View {
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(14), dp(8), dp(14), dp(8))
        }

        root.addView(TextView(this).apply {
            text = "Organ Player v0.1 - latency test (no samples yet)"
            textSize = 18f
        })

        status = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            textSize = 14f
            setPadding(0, dp(8), 0, dp(8))
        }
        root.addView(status)

        // buffer controls
        val controls = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        bufLabel = TextView(this).apply {
            textSize = 15f
            setPadding(dp(12), 0, dp(12), 0)
        }
        fun refreshLabel() { bufLabel.text = "Buffer: $bursts burst(s)" }
        refreshLabel()
        controls.addView(Button(this).apply {
            text = "Buffer -"
            setOnClickListener { bursts = maxOf(1, bursts - 1); Engine.setBursts(bursts); refreshLabel() }
        })
        controls.addView(bufLabel)
        controls.addView(Button(this).apply {
            text = "Buffer +"
            setOnClickListener { bursts = minOf(8, bursts + 1); Engine.setBursts(bursts); refreshLabel() }
        })
        controls.addView(Button(this).apply {
            text = "Restart audio"
            setOnClickListener { Engine.stop(); audioOk = Engine.start() }
        })
        controls.addView(Button(this).apply {
            text = "Reset stats"
            setOnClickListener { Engine.resetStats() }
        })
        root.addView(controls)

        // touch keys: C4 .. C5
        val names = arrayOf("C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B", "C")
        val keys = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        for (i in 0..12) {
            val note = 60 + i
            keys.addView(Button(this).apply {
                text = names[i]
                setOnTouchListener { v, e ->
                    when (e.actionMasked) {
                        MotionEvent.ACTION_DOWN -> {
                            v.parent.requestDisallowInterceptTouchEvent(true)
                            v.isPressed = true
                            Engine.noteOn(note, 100)
                        }
                        MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                            v.isPressed = false
                            Engine.noteOff(note)
                        }
                    }
                    true
                }
            }, LinearLayout.LayoutParams(0, dp(90), 1f))
        }
        root.addView(keys)

        root.addView(TextView(this).apply {
            text = "How to test: plug in your USB MIDI keyboard, play, and note how the delay feels. " +
                   "Try Buffer - until you hear crackles (xruns go up), then go one step back. " +
                   "Take a screenshot of this screen and send it with your notes."
            textSize = 13f
            setPadding(0, dp(10), 0, 0)
        })

        return ScrollView(this).apply { addView(root) }
    }
}
