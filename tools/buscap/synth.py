#!/usr/bin/env python3
"""synth.py - synthetic 200e-bus captures in the BUSCAP 1 dump format.

A Bus holds, per line, a list of low drives (t0_us, t1_us, level_mV).  Where
drives overlap the lowest level wins (wired AND); with no drive the line is
pulled to high_mv through the 4k7 pull-up, which gives an RC rise (tau_us) but
a fast fall (the FET pulls hard).  Typical levels: our driver ~60 mV, a C8051
~250 mV, a third party ~120 mV, highs 3300 mV.

Timing model (100 kHz, 10 us per bit): after START at t0 SCL falls at t0+5;
bit slot j has its low phase [a_j, a_j+5) and its high phase [a_j+5, a_j+10),
a_j = t0+5+10j (+ stretches).  SDA changes 1 us after SCL falls.  Slot
b%9 == 8 is the ACK slot; the receiver pulls SDA low 2 us after the fall.

Run `python3 synth.py clean|alf|stretch|thirdparty|recover` to print a dump.
"""
import math
import random
import sys

OURS_MV = 60.0
C8051_MV = 250.0
THIRD_MV = 120.0
HIGH_MV = 3300.0


class Bus:
    def __init__(self, length_us=4096, rate_hz=1_000_000, bits=10, vref_mv=3300,
                 tau_us=0.5, noise_mv=0.0, seed=1, high_mv=HIGH_MV, cell_us=0.25):
        self.length_us, self.rate_hz, self.bits, self.vref_mv = length_us, rate_hz, bits, vref_mv
        self.tau_us, self.noise_mv, self.high_mv, self.cell = tau_us, noise_mv, high_mv, cell_us
        self.rng = random.Random(seed)
        self.drives = {"sda": [], "scl": []}
        self.glitches = []                 # (line, sample_index, mV) single-sample spikes
        self.n = int(length_us * rate_hz / 1e6)

    def drive(self, line, t0, t1, mv):
        if t1 > t0:
            self.drives[line].append((t0, t1, mv))

    def master_frame(self, t0, data, drive_mv=OURS_MV, acks=None, ack_mv=C8051_MV,
                     stretch=None, stretch_mv=C8051_MV, stop=True, until_slot=None):
        """Drive a master write frame.  until_slot: stop driving from this slot on
        (a master that lost arbitration lets go).  stretch: {slot: extra_us}."""
        stretch = stretch or {}
        acks = acks if acks is not None else [True] * len(data)
        nslots = 9 * len(data)
        last = nslots if until_slot is None else min(until_slot, nslots)
        a = [t0 + 5.0]
        for j in range(nslots):
            a.append(a[j] + 10.0 + stretch.get(j, 0.0))
        self.drive("sda", t0, a[0] + 1, drive_mv)                 # START hold
        for j in range(nslots):
            s = stretch.get(j, 0.0)
            if j < last:
                self.drive("scl", a[j], a[j] + 5.0, drive_mv)
                if j % 9 != 8:
                    byte, k = divmod(j, 9)
                    if not (data[byte] >> (7 - k)) & 1:
                        self.drive("sda", a[j] + 1, a[j + 1] + 1, drive_mv)
            if s:
                self.drive("scl", a[j], a[j] + 5.0 + s, stretch_mv)
            if j % 9 == 8 and acks[j // 9]:
                self.drive("sda", a[j] + 2, a[j + 1] + 1, ack_mv)
        end = a[nslots]
        if stop and last == nslots:
            self.drive("scl", end, end + 5.0, drive_mv)
            self.drive("sda", end + 1, end + 7.0, drive_mv)
            end += 7.0
        return {"a": a, "t_stop": end if stop else None, "end": end}

    def render(self):
        """Return (sda_codes, scl_codes)."""
        ncell = int(self.length_us / self.cell) + 1
        alpha = 1 - math.exp(-self.cell / self.tau_us)
        full = (1 << self.bits) - 1
        out = {}
        for line in ("sda", "scl"):
            tgt = [self.high_mv] * ncell
            for t0, t1, mv in self.drives[line]:
                for c in range(max(0, int(t0 / self.cell)), min(ncell, int(t1 / self.cell))):
                    if mv < tgt[c]:
                        tgt[c] = mv
            v, vs = self.high_mv, []
            for c in range(ncell):
                v = v + (tgt[c] - v) * alpha if tgt[c] > v else tgt[c]
                vs.append(v)
            codes = []
            for i in range(self.n):
                x = vs[int(i * 1e6 / self.rate_hz / self.cell)]
                if self.noise_mv:
                    x += self.rng.gauss(0, self.noise_mv)
                codes.append(x)
            for ln, idx, mv in self.glitches:
                if ln == line:
                    codes[idx] = mv
            out[line] = [max(0, min(full, int(round(max(0.0, min(x, self.vref_mv))
                                                    * full / self.vref_mv)))) for x in codes]
        return out["sda"], out["scl"]

    def idx(self, t_us):
        return int(round(t_us * self.rate_hz / 1e6))

    def dump(self, trig_us, cause="ALF", tx=None, tx_start_us=None, tx_end_us=None, extra="",
             t_ms=123456, msr=0, overruns=0):
        sda, scl = self.render()
        txs = "-" if tx is None else "".join("%02X" % b for b in tx)
        ts = -1 if tx_start_us is None else self.idx(tx_start_us)
        te = -1 if tx_end_us is None else self.idx(tx_end_us)
        lines = ["BUSCAP 1",
                 "rate_hz=%d bits=%d vref_mv=%d n=%d trig=%d cause=%s%s"
                 % (self.rate_hz, self.bits, self.vref_mv, self.n, self.idx(trig_us), cause,
                    (" " + extra) if extra else ""),
                 "t_ms=%d msr=%08x overruns=%d" % (t_ms, msr, overruns),
                 "tx=%s tx_start=%d tx_end=%d" % (txs, ts, te)]
        lines += ["%03X%03X" % (a, b) for a, b in zip(sda, scl)]
        lines.append("END %d" % self.n)
        return "\n".join(lines) + "\n"


TX = [0x08, 0x00, 0x22, 0x14, 0xFF]       # the standing W04002214FF frame
T0 = 2900.0                               # START time in the 4096 us record


def clean_frame(**kw):
    """Our frame, every byte ACKed by a C8051; trigger 40 us after the STOP."""
    bus = Bus(**kw)
    f = bus.master_frame(T0, TX)
    return bus.dump(f["t_stop"] + 40, cause="MANUAL", tx=TX, tx_start_us=T0 - 3), bus, f


def alf_frame(alf_slot, other, trig_slots_after=3, **kw):
    """We send TX; another master (data `other`) drives SDA low at alf_slot where we
    sent 1 and carries on.  Trigger trig_slots_after bit times after the ALF slot."""
    bus = Bus(**kw)
    bus.master_frame(T0, TX, until_slot=alf_slot + 1)
    bus.master_frame(T0, other, drive_mv=THIRD_MV)
    trig = T0 + 5 + 10 * (alf_slot + trig_slots_after) + 3
    return bus.dump(trig, cause="ALF", tx=TX, tx_start_us=T0 - 3), bus


def stretch_frame(slot=17, extra_us=12.0, **kw):
    bus = Bus(**kw)
    f = bus.master_frame(T0, TX, stretch={slot: extra_us})
    return bus.dump(f["t_stop"] + 40, cause="MANUAL", tx=TX, tx_start_us=T0 - 3), bus


def thirdparty_start_frame(slot=4, **kw):
    """A third party pulls SDA low while SCL is high in `slot` (needs a 1 bit there)."""
    bus = Bus(**kw)
    f = bus.master_frame(T0, TX)
    a = f["a"][slot]
    bus.drive("sda", a + 7, a + 13, THIRD_MV)
    return bus.dump(a + 20, cause="ALF", tx=TX, tx_start_us=T0 - 3), bus


def recover_record(clocks=9, stuck_until_clock=6, never_release=False, **kw):
    """Bit-banged recovery: `clocks` SCL pulses, a stuck C8051 holding SDA until
    clock `stuck_until_clock`, then a STOP.  Trigger at the first clock."""
    kw.setdefault("length_us", 2400)
    bus = Bus(**kw)
    t = 200.0                                   # ~200 us pre-trigger
    bus.drive("sda", 0, t + 10 * stuck_until_clock + 1 if not never_release else 1e9, C8051_MV)
    for k in range(clocks):
        bus.drive("scl", t + 10 * k, t + 10 * k + 5, OURS_MV)
    t_end = t + 10 * clocks
    if not never_release:
        bus.drive("scl", t_end, t_end + 5, OURS_MV)
        bus.drive("sda", t_end + 1, t_end + 7, OURS_MV)    # STOP: SDA rises with SCL high
    return bus.dump(t, cause="RECOVER", tx=None, tx_start_us=None), bus


if __name__ == "__main__":
    name = sys.argv[1] if len(sys.argv) > 1 else "clean"
    if name == "clean":
        sys.stdout.write(clean_frame()[0])
    elif name == "alf":
        sys.stdout.write(alf_frame(4, [0x06, 0x00, 0x22, 0x14, 0xFF])[0])
    elif name == "stretch":
        sys.stdout.write(stretch_frame()[0])
    elif name == "thirdparty":
        sys.stdout.write(thirdparty_start_frame()[0])
    elif name == "recover":
        sys.stdout.write(recover_record()[0])
    else:
        sys.exit("unknown scenario %r" % name)
