package com.example.organplayer

import android.content.Context
import kotlin.math.pow

/** Minimal INI reader for GrandOrgue-style .organ files (keys are case-sensitive). */
class Ini(text: String) {
    val sections = LinkedHashMap<String, HashMap<String, String>>()

    init {
        var cur: HashMap<String, String>? = null
        for (raw in text.lineSequence()) {
            val line = raw.trim()
            if (line.isEmpty() || line[0] == ';') continue
            if (line[0] == '[' && line.endsWith("]")) {
                val m = HashMap<String, String>()
                sections[line.substring(1, line.length - 1).trim()] = m
                cur = m
            } else {
                val eq = line.indexOf('=')
                val c = cur
                if (eq > 0 && c != null) c[line.substring(0, eq).trim()] = line.substring(eq + 1).trim()
            }
        }
    }

    operator fun get(name: String): HashMap<String, String>? = sections[name]
}

/** One stop, ready for the native engine. Pipe i sounds MIDI note 36 + i. */
class StopModel(
    val name: String,
    val division: Int,            // 0 = Pedal, 1 = Great, 2 = Swell
    val tremulant: Boolean,
    val sampleIds: IntArray,      // index into OrganModel.samplePaths, -1 = no pipe
    val gains: FloatArray,        // linear gain (organ x stop x pipe levels)
    val cents: FloatArray         // tuning in cents
)

class OrganModel(
    val name: String,
    val divisionNames: List<String>,
    val stops: List<StopModel>,
    val samplePaths: List<String>,
    val tremPeriodMs: Float,
    val tremDepthPct: Float
)

object OdfParser {
    private fun n3(i: Int): String = i.toString().padStart(3, '0')
    private fun num(m: Map<String, String>?, key: String, def: Float): Float = m?.get(key)?.toFloatOrNull() ?: def
    private fun db(x: Float): Float = 10f.pow(x / 20f)

    /** Reads the simple format made by tools/make_default_organ.py (pipes listed inside each stop). */
    fun parse(text: String): OrganModel {
        val ini = Ini(text)
        val org = ini["Organ"] ?: throw IllegalArgumentException("No [Organ] section in the .organ file")
        val orgLevel = num(org, "AmplitudeLevel", 100f) / 100f * db(num(org, "Gain", 0f))
        val orgCents = num(org, "PitchTuning", 0f) + num(org, "PitchCorrection", 0f)
        val nManuals = org["NumberOfManuals"]?.toIntOrNull() ?: 1
        val hasPedals = org["HasPedals"]?.uppercase() == "Y"

        val tremGroups = HashSet<Int>()
        for (w in 1..(org["NumberOfWindchestGroups"]?.toIntOrNull() ?: 0)) {
            val ws = ini["WindchestGroup${n3(w)}"] ?: ini["Windchest${n3(w)}"] ?: continue
            if ((ws["NumberOfTremulants"]?.toIntOrNull() ?: 0) > 0) tremGroups.add(w)
        }
        val trem = ini["Tremulant001"]

        val pathIds = LinkedHashMap<String, Int>()
        val stops = ArrayList<StopModel>()
        val divNames = ArrayList<String>()
        for (d in 0..nManuals) divNames.add(if (d == 0) "Pedal" else "Manual $d")

        for (m in (if (hasPedals) 0 else 1)..nManuals) {
            val man = ini["Manual${n3(m)}"] ?: continue
            man["Name"]?.let { divNames[m] = it }
            for (k in 1..(man["NumberOfStops"]?.toIntOrNull() ?: 0)) {
                val sid = man["Stop${n3(k)}"]?.toIntOrNull() ?: continue
                val st = ini["Stop${n3(sid)}"] ?: continue
                val nPipes = st["NumberOfLogicalPipes"]?.toIntOrNull() ?: 0
                val stopLevel = num(st, "AmplitudeLevel", 100f) / 100f * db(num(st, "Gain", 0f))
                val stopCents = num(st, "PitchTuning", 0f) + num(st, "PitchCorrection", 0f)
                val ids = IntArray(nPipes) { -1 }
                val gains = FloatArray(nPipes) { 1f }
                val cents = FloatArray(nPipes)
                for (i in 1..nPipes) {
                    val raw = st["Pipe${n3(i)}"]
                    if (raw.isNullOrBlank() || raw.startsWith("REF:", ignoreCase = true)) continue
                    val path = raw.replace('\\', '/').trimStart('/')
                    ids[i - 1] = pathIds.getOrPut(path) { pathIds.size }
                    gains[i - 1] = orgLevel * stopLevel *
                        (num(st, "Pipe${n3(i)}AmplitudeLevel", 100f) / 100f) *
                        db(num(st, "Pipe${n3(i)}Gain", 0f))
                    cents[i - 1] = orgCents + stopCents +
                        num(st, "Pipe${n3(i)}PitchTuning", 0f) + num(st, "Pipe${n3(i)}PitchCorrection", 0f)
                }
                val hasTrem = tremGroups.contains(st["WindchestGroup"]?.toIntOrNull() ?: 0)
                stops.add(StopModel(st["Name"] ?: "Stop $sid", m, hasTrem, ids, gains, cents))
            }
        }
        return OrganModel(
            org["ChurchName"] ?: "Organ", divNames, stops, pathIds.keys.toList(),
            num(trem, "Period", 180f), num(trem, "AmpModDepth", 15f)
        )
    }
}

/** What the loader has produced so far (process-wide, survives the Activity being recreated). */
object OrganState {
    @Volatile var model: OrganModel? = null
    @Volatile var loading = false
    @Volatile var error: String? = null
}

object OrganLoader {
    /** Parses the built-in organ and starts loading all samples into RAM on native worker threads. */
    fun start(context: Context) {
        val app = context.applicationContext
        OrganState.loading = true
        OrganState.error = null
        Thread {
            try {
                val text = app.assets.open("organ/Default.organ").bufferedReader(Charsets.ISO_8859_1).use { it.readText() }
                val m = OdfParser.parse(text)
                Engine.clearOrgan()
                m.stops.forEachIndexed { i, s ->
                    Engine.setStop(i, s.division, s.tremulant, s.sampleIds, s.gains, s.cents)
                }
                Engine.setTremParams(m.tremPeriodMs, m.tremDepthPct)
                Engine.loadSamples(app.assets, Array(m.samplePaths.size) { "organ/" + m.samplePaths[it] })
                OrganState.model = m
            } catch (e: Throwable) {
                OrganState.error = e.toString()
            }
        }.start()
    }
}
