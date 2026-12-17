package com.example.organplayer

import android.app.Activity
import android.graphics.Color
import android.graphics.Typeface
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView

/**
 * v0.1 step 7a - the built-in organ (38 stops, real samples in RAM) with a simple test console:
 * stop buttons, touch keys, tremulant, volume and the latency status. The real console comes in step 8.
 */
class MainActivity : Activity() {
    private val ui = Handler(Looper.getMainLooper())
    private lateinit var midi: MidiHost
    private lateinit var loadText: TextView
    private var status: TextView? = null
    private var bufLabel: TextView? = null
    private var playBuilt = false
    private var audioOn = false
    private var audioOk = false

    private var bursts = 2
    private var tremOn = false
    private var stopOn = BooleanArray(0)

    private val tick = object : Runnable {
        override fun run() {
            val err = OrganState.error
            val m = OrganState.model
            if (err != null) {
                loadText.text = "Could not load the organ:\n$err"
            } else if (m == null) {
                loadText.text = "Reading the organ definition..."
            } else if (!Engine.loadFinished()) {
                loadText.text = "Loading samples into RAM...\n${Engine.loadDone()} of ${Engine.loadTotal()} files  " +
                    "(${Engine.loadedMb()} MB)\nFailed: ${Engine.loadFailed()}"
            } else {
                if (!playBuilt) { setContentView(buildPlayUi(m)); playBuilt = true }
                if (!audioOn) startAudio(m)
                updateStatus()
            }
            ui.postDelayed(this, 250)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        midi = MidiHost(this)
        loadText = TextView(this).apply {
            textSize = 18f
            setPadding(dp(24), dp(24), dp(24), dp(24))
            text = "Starting..."
        }
        setContentView(loadText)
    }

    override fun onStart() {
        super.onStart()
        if (OrganState.model == null && !OrganState.loading) OrganLoader.start(this)
        midi.start()
        ui.post(tick)
    }

    override fun onStop() {
        ui.removeCallbacks(tick)
        midi.stop()
        Engine.stop()
        audioOn = false
        super.onStop()
    }

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()

    /** (Re)start the audio stream and re-send everything the engine forgot (stops, tremulant). */
    private fun startAudio(m: OrganModel) {
        Engine.setBursts(bursts)
        audioOk = Engine.start()
        audioOn = true
        if (audioOk) {
            for (i in m.stops.indices) if (stopOn[i]) Engine.setStopOn(i, true)
            Engine.setTremulant(tremOn)
        }
    }

    private fun updateStatus() {
        val s = status ?: return
        val names = midi.names()
        val midiLine = if (names.isEmpty()) "MIDI: none (plug in a USB keyboard)"
                       else "MIDI: connected - " + names.joinToString(", ")
        var text = (if (audioOk) Engine.stats() else "Audio failed to start") + "\n" + midiLine
        if (Engine.loadFailed() > 0) text += "\nSAMPLES FAILED: ${Engine.loadFailed()}\n${Engine.loadError()}"
        s.text = text
    }

    private fun buildPlayUi(m: OrganModel): View {
        stopOn = BooleanArray(m.stops.size)
        // a first sound right away: Principal 8' (Great), Gedackt 8' (Swell), Subbas 16' (Pedal)
        for ((i, s) in m.stops.withIndex()) {
            if ((s.division == 1 && s.name == "Principal 8'") ||
                (s.division == 2 && s.name == "Gedackt 8'") ||
                (s.division == 0 && s.name == "Subbas 16'")) stopOn[i] = true
        }

        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), dp(6), dp(12), dp(6))
        }
        root.addView(TextView(this).apply {
            text = "Organ Player v0.1 - ${m.name} (${m.stops.size} stops)"
            textSize = 16f
        })

        val st = TextView(this).apply {
            typeface = Typeface.MONOSPACE
            textSize = 11f
            setPadding(0, dp(4), 0, dp(4))
        }
        status = st
        root.addView(st)

        // ---- row 1: buffer ----
        val row1 = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val bl = TextView(this).apply { textSize = 14f; setPadding(dp(10), 0, dp(10), 0) }
        bufLabel = bl
        fun refreshLabel() { bl.text = "Buffer: $bursts burst(s)" }
        refreshLabel()
        row1.addView(Button(this).apply {
            text = "Buffer -"
            setOnClickListener { bursts = maxOf(1, bursts - 1); Engine.setBursts(bursts); refreshLabel() }
        })
        row1.addView(bl)
        row1.addView(Button(this).apply {
            text = "Buffer +"
            setOnClickListener { bursts = minOf(8, bursts + 1); Engine.setBursts(bursts); refreshLabel() }
        })
        row1.addView(Button(this).apply {
            text = "Restart audio"
            setOnClickListener { Engine.stop(); startAudio(m) }
        })
        row1.addView(Button(this).apply {
            text = "Reset stats"
            setOnClickListener { Engine.resetStats() }
        })
        root.addView(row1)

        // ---- row 2: tremulant, panic, volume ----
        val row2 = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = android.view.Gravity.CENTER_VERTICAL
        }
        row2.addView(Button(this).apply {
            text = "Tremulant"
            isAllCaps = false
            fun paint() { setBackgroundColor(if (tremOn) 0xFF2E7D32.toInt() else 0xFF4A4A4A.toInt()); setTextColor(Color.WHITE) }
            paint()
            setOnClickListener { tremOn = !tremOn; Engine.setTremulant(tremOn); paint() }
        })
        row2.addView(Button(this).apply {
            text = "Panic"
            setOnClickListener { Engine.allOff() }
        })
        row2.addView(TextView(this).apply { text = "Volume"; textSize = 14f; setPadding(dp(14), 0, dp(6), 0) })
        row2.addView(SeekBar(this).apply {
            max = 100
            progress = 35
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(seekBar: SeekBar?, p: Int, fromUser: Boolean) { Engine.setMaster(p / 100f) }
                override fun onStartTrackingTouch(seekBar: SeekBar?) {}
                override fun onStopTrackingTouch(seekBar: SeekBar?) {}
            })
        }, LinearLayout.LayoutParams(dp(220), ViewGroup.LayoutParams.WRAP_CONTENT))
        root.addView(row2)

        // ---- stops: Pedal | Great | Swell (two columns) ----
        val cols = Array(4) { LinearLayout(this).apply { orientation = LinearLayout.VERTICAL } }
        val titles = arrayOf(m.divisionNames.getOrElse(0) { "Pedal" }, m.divisionNames.getOrElse(1) { "Great" },
                             m.divisionNames.getOrElse(2) { "Swell" }, "")
        for (c in 0..3) cols[c].addView(TextView(this).apply { text = titles[c]; textSize = 12f; setTypeface(null, Typeface.BOLD) })
        val swell = m.stops.withIndex().filter { it.value.division == 2 }
        val half = (swell.size + 1) / 2
        for ((i, s) in m.stops.withIndex()) {
            val col = when (s.division) {
                0 -> 0
                1 -> 1
                else -> if (swell.indexOfFirst { it.index == i } < half) 2 else 3
            }
            cols[col].addView(stopButton(i, s), LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(38)).apply {
                topMargin = dp(2)
            })
        }
        val stopsRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        for (c in 0..3) stopsRow.addView(cols[c], LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dp(4)
        })
        root.addView(stopsRow)

        // ---- touch keys ----
        var touchDiv = 1
        var octave = 0
        val divRow = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val divButtons = ArrayList<Button>()
        val divLabels = arrayOf("Pedal", "Great", "Swell")
        fun paintDivs() { for ((d, b) in divButtons.withIndex()) b.setBackgroundColor(if (d == touchDiv) 0xFF1565C0.toInt() else 0xFF4A4A4A.toInt()) }
        for (d in 0..2) {
            val b = Button(this).apply {
                text = "Keys: ${divLabels[d]}"
                isAllCaps = false
                setTextColor(Color.WHITE)
                setOnClickListener {
                    touchDiv = d
                    octave = if (d == 0) -24 else 0
                    paintDivs()
                }
            }
            divButtons.add(b)
            divRow.addView(b)
        }
        divRow.addView(Button(this).apply { text = "Oct -"; setOnClickListener { octave -= 12 } })
        divRow.addView(Button(this).apply { text = "Oct +"; setOnClickListener { octave += 12 } })
        paintDivs()
        root.addView(divRow)

        val names = arrayOf("C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B", "C")
        val keys = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        for (i in 0..12) {
            var downNote = -1
            var downDiv = 1
            keys.addView(Button(this).apply {
                text = names[i]
                setOnTouchListener { v, e ->
                    when (e.actionMasked) {
                        MotionEvent.ACTION_DOWN -> {
                            v.parent.requestDisallowInterceptTouchEvent(true)
                            v.isPressed = true
                            downNote = 60 + octave + i
                            downDiv = touchDiv
                            Engine.key(downDiv, downNote, true)
                        }
                        MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                            v.isPressed = false
                            if (downNote >= 0) Engine.key(downDiv, downNote, false)
                            downNote = -1
                        }
                    }
                    true
                }
            }, LinearLayout.LayoutParams(0, dp(80), 1f))
        }
        root.addView(keys)

        root.addView(TextView(this).apply {
            text = "Test console for step 7a: switch stops on or off, play with the touch keys or a USB keyboard " +
                   "(MIDI channel 1 = Great, 2 = Swell, 3 = Pedal). Screenshot this screen if something sounds wrong."
            textSize = 12f
            setPadding(0, dp(8), 0, 0)
        })
        return ScrollView(this).apply { addView(root) }
    }

    private fun stopButton(idx: Int, s: StopModel): Button = Button(this).apply {
        text = s.name
        isAllCaps = false
        textSize = 11f
        minHeight = 0
        minimumHeight = 0
        setPadding(dp(4), 0, dp(4), 0)
        setTextColor(Color.WHITE)
        fun paint() { setBackgroundColor(if (stopOn[idx]) 0xFF2E7D32.toInt() else 0xFF4A4A4A.toInt()) }
        paint()
        setOnClickListener {
            stopOn[idx] = !stopOn[idx]
            Engine.setStopOn(idx, stopOn[idx])
            paint()
        }
    }
}
