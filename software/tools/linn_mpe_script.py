#!/usr/bin/env python3
"""Scripted MPE stream for bench-checking the LinnStrument app on the Xenomorpher.

Sends to the "Xenomorpher" USB MIDI port (needs `pip install mido python-rtmidi`).
Usage: linn_mpe_script.py PHASE [--port NAME]
Phases:
  octaves  Mono: hold C1, C2, C3 (MIDI 24/36/48) 6 s each on ch2 -> out A 0.000/1.200/2.400 V
           (Pitch scale 1.2 V/oct, the default; at 1 V/oct 0.000/1.000/2.000 V)
  bend     Mono: MCM + RPN0=48, hold C2, bend ch2 to +full over 3 s (-> about +48 st), back
  rpn24    RPN0=24 on ch2 then the same bend: travel halves
  poly     5 fingers ch2..ch6 (steal in Poly 4), release in order, then velocity-0 note-off
  faders   CC1..CC8 on ch1 to 0,18,36,...,127 (Faders mode bars), hold 8 s
  panic    all notes off on every channel
"""
import sys, time
import mido

def port(name):
    for n in mido.get_output_names():
        if name.lower() in n.lower():
            return mido.open_output(n)
    sys.exit(f"no MIDI output matching {name!r}: {mido.get_output_names()}")

def cc(o, ch, n, v): o.send(mido.Message('control_change', channel=ch, control=n, value=v))
def rpn(o, ch, msb, lsb, val):
    cc(o, ch, 101, msb); cc(o, ch, 100, lsb); cc(o, ch, 6, val); cc(o, ch, 101, 127); cc(o, ch, 100, 127)
def on(o, ch, n, v=100): o.send(mido.Message('note_on', channel=ch, note=n, velocity=v))
def off(o, ch, n, v=64): o.send(mido.Message('note_off', channel=ch, note=n, velocity=v))
def bend(o, ch, v): o.send(mido.Message('pitchwheel', channel=ch, pitch=v))
def say(s): print(s, flush=True)

def sweep(o, ch, to, secs):
    steps = 60
    for i in range(steps + 1):
        bend(o, ch, int(to * i / steps)); time.sleep(secs / steps)

def main():
    if len(sys.argv) < 2: sys.exit(__doc__)
    phase = sys.argv[1]
    name = sys.argv[sys.argv.index('--port') + 1] if '--port' in sys.argv else 'Xenomorpher'
    o = port(name)
    if phase == 'octaves':
        for n, v in ((24, '0.000'), (36, '1.200'), (48, '2.400')):
            say(f"hold MIDI {n}: out A should read {v} V, gate B high"); on(o, 1, n); time.sleep(6); off(o, 1, n)
        say("released: gate B low")
    elif phase in ('bend', 'rpn24'):
        rpn(o, 0, 0, 6, 15)                     # MCM lower zone, 15 member channels
        rpn(o, 1, 0, 0, 48 if phase == 'bend' else 24)
        bend(o, 1, 0); on(o, 1, 36)
        say("C2 held; bending up over 3 s"); sweep(o, 1, 8191, 3); time.sleep(3)
        say("back to centre"); sweep(o, 1, 0, 2); time.sleep(1); off(o, 1, 36)
    elif phase == 'poly':
        notes = [(1, 48), (2, 52), (3, 55), (4, 59), (5, 62)]
        for ch, n in notes:
            say(f"finger ch{ch+1} note {n}"); bend(o, ch, 0); o.send(mido.Message('aftertouch', channel=ch, value=20 * ch)); on(o, ch, n); time.sleep(1.5)
        time.sleep(3)
        for ch, n in notes[:-1]:
            say(f"release ch{ch+1} note {n}"); off(o, ch, n); time.sleep(1)
        ch, n = notes[-1]; say("last finger released by velocity-0 note-on"); on(o, ch, n, 0)
    elif phase == 'faders':
        for i in range(8):
            cc(o, 0, i + 1, min(127, i * 18))
        say("faders set 0..127 across A..H; hold 8 s"); time.sleep(8)
    elif phase == 'panic':
        for ch in range(16): cc(o, ch, 123, 0)
        say("all notes off sent")
    else:
        sys.exit(__doc__)

if __name__ == '__main__':
    main()
