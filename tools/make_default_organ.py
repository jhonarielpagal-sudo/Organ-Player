#!/usr/bin/env python3
"""
make_default_organ.py - gumagawa ng Default.organ (2 manual + pedal) mula sa
PiteaMHS.organ at PiteaExtended.organ at sa mga totoong .wav na nasa assets/organ.

 - Kinokopya ang gain at tuning ng bawat pipe (hindi binabago)
 - Walang release samples (tinanggal na)
 - Kung kulang ang nota sa isang stop (hal. 58 lang sa 61), hinihiram ang pinakamalapit
   na nota (hanggang 3 semitone) at itinutuno ang pitch gamit ang PitchTuning
 - Ang stop na walang folder sa disk ay lalaktawan

Gamit (sa ~/Organ-Player):
    python3 tools/make_default_organ.py
    python3 tools/make_default_organ.py --assets app/src/main/assets/organ --no-disk   (walang disk check)
"""
import argparse, configparser, math, os, re, sys

MAX_BORROW = 3          # pinakamalayong hiram, semitones
BASE = 36               # unang MIDI note ng bawat manual/pedal

# (pangalan, MHS Stop#, Extended Rank#, AmplitudeLevel ng stop)
#  - pipes (file, gain, tuning) = galing sa PiteaExtended.organ [Rank]; kung walang Extended rank, sa MHS
#  - AmplitudeLevel ng stop = galing sa MHS (balanse ng volume); None = wala
PEDAL = [("Subbas 16'", 1, 1, None), ("Oktava 8'", 2, 2, None), ("Gedakt 8'", 3, 4, None),
         ("Oktava 4'", 4, 5, None), ("Basun 16'", 5, 11, 70), ("Kontrabasun 32'", None, 10, None),
         ("Trumpet 8'", 6, 51, 95), ("Clairon 4'", 7, 52, 95)]
MAN1 = [("Gedackt Pommer 16'", 8, 14, None), ("Principal 8'", 9, 13, 140), ("Dubbelflojt 8'", 10, 16, 160),
        ("Gamba 8'", 28, 42, 120), ("Oktava 4'", 11, 18, 140), ("Quinte 2 2/3'", 20, 30, None),
        ("Oktava 2'", 12, 20, None), ("Mixtur IV", 13, 22, None), ("Cornet V", 14, 21, None),
        ("Trumpet 8'", 15, 23, None)]
MAN2 = [("Borduna 16'", 25, 39, None), ("Gedackt 8'", 16, 24, None), ("Flute harmonique 8'", 27, 41, 105),
        ("Flute d'Amore 8'", 17, None, None), ("Salicional 8'", None, 27, None), ("Voix celeste 8'", 29, 43, 110),
        ("Unda Maris 8'", None, 28, None), ("Principal 4'", 19, 25, None), ("Koppelflojt 4'", 18, 29, None),
        ("Waldflojt 2'", 21, 31, None), ("Kvinta 2 2/3'", 20, 30, None), ("Ters 1 3/5'", 22, 32, None),
        ("Scharf III", 23, 34, None), ("Mixtur V", 32, 48, None), ("Oboe 8'", 33, 49, None),
        ("Clarinette 8'", None, 38, None), ("Cromorne 8'", 24, 37, None), ("Voix humaine 8'", None, 50, None),
        ("Trompette harmonique 8'", 34, 51, 95), ("Clairon 4'", 35, 52, 95)]
# Division names: Pedal, Great, Swell. Flute d'Amore: MHS lang (ang pinakamababang 12 nota ay REF sa Gedackt 8')
MANUALS = [("Pedal", 32, PEDAL, 1), ("Great", 61, MAN1, 2), ("Swell", 61, MAN2, 3)]

def load(path):
    c = configparser.RawConfigParser(strict=False, interpolation=None)
    c.optionxform = str
    c.read_string(open(path, encoding='latin1').read())
    return c

def fl(sec, key, dflt):
    try: return float(sec.get(key, dflt))
    except ValueError: return float(dflt)

def level_db(org):
    return fl(org, 'Gain', 0) + 20 * math.log10(max(fl(org, 'AmplitudeLevel', 100), 1e-6) / 100)

class Src:
    def __init__(self, ini, kind):
        self.ini, self.kind = ini, kind
    def section(self, n):
        return self.ini['%s%03d' % ('Stop' if self.kind == 'M' else 'Rank', n)]

    def pipe(self, sec, i, depth=0):
        """(file, gain_db, cents, amp) ng Pipe i; sinusundan ang REF."""
        v = sec.get('Pipe%03d' % i)
        if not v: return None
        g = fl(sec, 'Pipe%03dGain' % i, 0)
        t = fl(sec, 'Pipe%03dPitchTuning' % i, 0) + fl(sec, 'Pipe%03dPitchCorrection' % i, 0)
        a = fl(sec, 'Pipe%03dAmplitudeLevel' % i, 100) / 100
        if v.upper().startswith('REF:') and depth < 5:
            _, m, s, p = v.split(':')
            man = self.ini['Manual%03d' % int(m)]
            rsec = self.ini['Stop' + man['Stop%03d' % int(s)]]
            r = self.pipe(rsec, int(p), depth + 1)
            if not r: return None
            f, rg, rt, ra = r
            rt += fl(rsec, 'PitchTuning', 0) + fl(rsec, 'PitchCorrection', 0)
            ra *= fl(rsec, 'AmplitudeLevel', 100) / 100
            rg += fl(rsec, 'Gain', 0)
            return f, g + rg, t + rt, a * ra
        return v, g, t, a

    def pipes_by_midi(self, sec):
        n = int(sec.get('NumberOfLogicalPipes', 0))
        if 'FirstMidiNoteNumber' in sec: first = int(sec['FirstMidiNoteNumber'])
        else: first = BASE + int(sec.get('FirstAccessiblePipeLogicalKeyNumber', 1)) - 1
        out = {}
        for i in range(1, n + 1):
            p = self.pipe(sec, i)
            if p: out[first + i - 1] = p
        return out

class Disk:
    def __init__(self, root, enabled):
        self.enabled, self.idx = enabled, {}
        if enabled:
            for d, _, fs in os.walk(root):
                for f in fs:
                    if f.lower().endswith('.wav'):
                        rel = os.path.relpath(os.path.join(d, f), root).replace(os.sep, '/')
                        self.idx[rel.lower()] = rel
    def real(self, f):
        """totoong pangalan sa disk (case-insensitive) o None."""
        rel = f.replace('\\', '/')
        if not self.enabled: return rel
        return self.idx.get(rel.lower())

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--assets', default='app/src/main/assets/organ')
    ap.add_argument('--out', default=None)
    ap.add_argument('--no-disk', action='store_true')
    a = ap.parse_args()
    out_path = a.out or os.path.join(a.assets, 'Default.organ')
    mhs = Src(load(os.path.join(a.assets, 'PiteaMHS.organ')), 'M')
    ext = Src(load(os.path.join(a.assets, 'PiteaExtended.organ')), 'E')
    disk = Disk(a.assets, not a.no_disk)
    srcs = {'M': mhs, 'E': ext}
    lvl = {k: level_db(s.ini['Organ']) for k, s in srcs.items()}
    org_amp = fl(mhs.ini['Organ'], 'AmplitudeLevel', 100)

    stops_out, report, nstops = [], [], 0
    man_stops = []
    for mi, (mname, nkeys, defs, chest) in enumerate(MANUALS):
        ids = []
        for name, mnum, enum, alv in defs:
            if enum is not None: kind, S, sec = 'E', ext, ext.section(enum)
            else: kind, S, sec = 'M', mhs, mhs.section(mnum)
            src = S.pipes_by_midi(sec)
            real = {m: disk.real(p[0]) for m, p in src.items()}
            have = {m: p for m, p in src.items() if real[m]}
            if len(have) < 8:
                report.append("LAKTAW  %-9s %-26s (folder/files wala sa disk)" % (mname, name)); continue
            nstops += 1; sid = nstops; ids.append(sid)
            lines = ["[Stop%03d]" % sid, "Name=%s" % name, "DefaultToEngaged=N",
                     "FirstAccessiblePipeLogicalKeyNumber=1", "NumberOfAccessiblePipes=%d" % nkeys,
                     "FirstAccessiblePipeLogicalPipeNumber=1", "NumberOfLogicalPipes=%d" % nkeys,
                     "FirstMidiNoteNumber=%d" % BASE, "WindchestGroup=%d" % chest]
            if alv is not None: lines.append("AmplitudeLevel=%g" % alv)
            for k in ('PitchCorrection', 'PitchTuning', 'HarmonicNumber'):
                if k in sec: lines.append("%s=%s" % (k, sec[k]))
            if kind == 'M' and 'AmplitudeLevel' in sec and alv is None:
                lines.append("AmplitudeLevel=%s" % sec['AmplitudeLevel'])
            borrowed, silent = [], 0
            for i in range(1, nkeys + 1):
                m = BASE + i - 1
                use, shift = None, 0
                if m in have: use = m
                elif m not in src: pass          # labas sa sakop ng stop (hal. Cornet/Celeste): tahimik
                else:
                    for d in range(1, MAX_BORROW + 1):       # mas gusto ang mas mababang nota
                        if m - d in have: use, shift = m - d, 100 * d; break
                        if m + d in have: use, shift = m + d, -100 * d; break
                if use is None: silent += 1; continue
                f, g, t, amp = have[use]
                p = "Pipe%03d" % i
                lines.append("%s=%s" % (p, real[use].replace('/', '\\')))
                if abs(g) > 1e-6: lines.append("%sGain=%.3f" % (p, g))
                if abs(t + shift) > 1e-6: lines.append("%sPitchTuning=%.3f" % (p, t + shift))
                if abs(amp - 1) > 1e-6: lines.append("%sAmplitudeLevel=%.3f" % (p, amp * 100))
                if use != m: borrowed.append(m)
            report.append("OK      %-9s %-26s src=%s pipes=%d borrowed=%s silent=%d"
                          % (mname, name, kind + str(enum or mnum), nkeys - silent, borrowed or '-', silent))
            stops_out.append("\n".join(lines))
        man_stops.append(ids)

    # ---- mga seksyon ----
    o = ["[Organ]", "ChurchName=Pitea Default", "NumberOfManuals=2", "HasPedals=Y",
         "AmplitudeLevel=%s" % ("%g" % org_amp), "NumberOfEnclosures=0", "NumberOfTremulants=1",
         "NumberOfWindchestGroups=3", "NumberOfReversiblePistons=0", "NumberOfGenerals=0",
         "NumberOfDivisionalCouplers=0", "NumberOfPanels=0", "NumberOfRanks=0", ""]
    for w, nm in enumerate(["Pedal", "Great", "Swell"], 1):
        trem = (w >= 2)         # ang Tremulant ay para sa Great at Swell, hindi sa Pedal
        o += ["[WindchestGroup%03d]" % w, "Name=%s" % nm, "NumberOfEnclosures=0",
              "NumberOfTremulants=%d" % (1 if trem else 0)] + (["Tremulant001=1"] if trem else []) + [""]
    o += ["[Tremulant001]", "Name=Tremulant", "DefaultToEngaged=N", "Period=180",
          "AmpModDepth=15", "StartRate=6", "StopRate=6", ""]
    cps = [  # (name, source manual, dest manual, keyshift)
        ("Swell/Pedal", 0, 2, 0), ("Great/Pedal", 0, 1, 0),
        ("Swell/Great", 1, 2, 0), ("Great 4'/Great", 1, 1, 12), ("Swell 16'/Swell", 2, 2, -12)]
    cmap = {0: [], 1: [], 2: []}
    for ci, (nm, sm, dm, ks) in enumerate(cps, 1):
        o += ["[Coupler%03d]" % ci, "Name=%s" % nm, "UnisonOff=N", "DestinationManual=%d" % dm,
              "DestinationKeyshift=%d" % ks, "DefaultToEngaged=N", ""]
        cmap[sm].append(ci)
    for mi, (mname, nkeys, _, _) in enumerate(MANUALS):
        o += ["[Manual%03d]" % mi, "Name=%s" % mname, "NumberOfLogicalKeys=%d" % nkeys,
              "FirstAccessibleKeyLogicalKeyNumber=1", "FirstAccessibleKeyMIDINoteNumber=%d" % BASE,
              "NumberOfAccessibleKeys=%d" % nkeys, "NumberOfStops=%d" % len(man_stops[mi]),
              "NumberOfCouplers=%d" % len(cmap[mi]), "NumberOfTremulants=%d" % (1 if mi >= 1 else 0)]
        o += ["Stop%03d=%d" % (k, s) for k, s in enumerate(man_stops[mi], 1)]
        o += ["Coupler%03d=%d" % (k, c) for k, c in enumerate(cmap[mi], 1)]
        if mi >= 1: o.append("Tremulant001=1")
        o.append("")
    text = "\n".join(o) + "\n" + "\n\n".join(stops_out) + "\n"
    open(out_path, 'w', encoding='ascii', errors='replace').write(text)
    print("\n".join(report))
    print("\nNaisulat: %s  (%d stops, %.0f KB)" % (out_path, nstops, len(text) / 1024))

if __name__ == '__main__':
    main()
