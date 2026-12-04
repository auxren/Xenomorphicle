#!/usr/bin/env python3
"""buscap.py - decode a Xenomorpher bus capture (BUSCAP 1 dump) of the 200e I2C bus.

Usage: buscap.py [file|-] [--refs refs.json]

Stdlib only.  The decode logic is importable: parse_dump(), analyze(), render().
Times are microseconds relative to the trigger sample (index `trig`); an edge
is stamped with the index of the first sample that shows the new level.

Frame bit numbering (the "ALF bit index"): bits are counted from 0 in SCL
rises since the last START.  Frame bit b is "byte b//9 bit b%9": bit 0..7 are
the data bits MSB first, bit 8 is the ACK slot.  So byte 1 bit 0 is frame
bit 9, and the very first address bit is byte 0 bit 0 (frame bit 0).
"""
import argparse
import json
import math
import re
import statistics
import sys

HALF_BIT_US = 5.0            # our 100 kHz half bit
STRETCH_MARGIN_US = 2.0      # SCL low longer than HALF_BIT+margin = a stretch
V_IL_MV = 1000.0             # I2C 0.3*3.3 V: below this is a logic 0
V_IH_MV = 2300.0             # I2C 0.7*3.3 V: above this is a logic 1
SETTLE_US = 1.0              # a level must hold >= this (min 2 samples) to count
# tx_start is stamped by the firmware just before Wire.endTransmission(), which
# first waits for an idle bus (up to 16 ms), and tx_end right after it returns.
# Our START is in [tx_start, tx_end], and it is the first START there whose
# address byte equals the first byte of tx=. A frame that was already running
# or one from a third party carries another address (or lies outside). The
# margin covers the ADC sampling phase at either end of the window.
OUR_WINDOW_MARGIN_US = 2.0
HOLD_TAIL_US = 2.0           # a low <= this that touches a slot start is the previous
                             # bit's driver letting go (I2C data hold), not a new low


class DumpError(ValueError):
    pass


class Block:
    def __init__(self):
        self.rate_hz = 0
        self.bits = 10
        self.vref_mv = 3300
        self.n = 0
        self.trig = 0
        self.cause = "?"
        self.tx = None           # list of ints, or None
        self.tx_start = -1
        self.tx_end = -1
        self.extra = {}          # unknown / informational keys
        self.sda_codes = []
        self.scl_codes = []

    def to_mv(self, codes):
        full = (1 << self.bits) - 1
        return [c * self.vref_mv / full for c in codes]

    @property
    def sda_mv(self):
        return self.to_mv(self.sda_codes)

    @property
    def scl_mv(self):
        return self.to_mv(self.scl_codes)


# ---------------------------------------------------------------- parsing
_KV = re.compile(r"(\w+)=(.*?)(?=\s+\w+=|\s*$)")
_OPENER = re.compile(r"^BUSCAP (\d+)$")
_SAMPLE = re.compile(r"^[0-9A-Fa-f]{6}$")


def _parse_tx(v):
    v = v.strip()
    if v in ("", "-"):
        return None
    h = re.sub(r"(0x|[\s,])", "", v, flags=re.I)
    if len(h) % 2 or not re.fullmatch(r"[0-9a-fA-F]+", h):
        raise DumpError("bad tx= value %r" % v)
    return [int(h[i:i + 2], 16) for i in range(0, len(h), 2)]


def _finish(blk, hdr, end_n):
    try:
        blk.rate_hz = int(hdr["rate_hz"])
        blk.n = int(hdr["n"])
        blk.trig = int(hdr["trig"])
    except KeyError as e:
        raise DumpError("header missing %s" % e)
    blk.bits = int(hdr.get("bits", 10))
    blk.vref_mv = int(hdr.get("vref_mv", 3300))
    blk.cause = hdr.get("cause", "?")
    blk.tx = _parse_tx(hdr.get("tx", "-"))
    blk.tx_start = int(hdr.get("tx_start", -1))
    blk.tx_end = int(hdr.get("tx_end", -1))
    known = ("rate_hz", "bits", "vref_mv", "n", "trig", "cause", "tx", "tx_start", "tx_end")
    blk.extra = {k: v for k, v in hdr.items() if k not in known}
    if blk.bits not in (8, 10, 12):
        raise DumpError("unsupported bits=%d" % blk.bits)
    if not len(blk.sda_codes) == blk.n == end_n:
        raise DumpError("sample count mismatch: header n=%d, got %d lines, END %d"
                        % (blk.n, len(blk.sda_codes), end_n))
    if not 0 <= blk.trig < blk.n:
        raise DumpError("trig=%d outside 0..%d" % (blk.trig, blk.n - 1))
    full = (1 << blk.bits) - 1
    if any(c > full for c in blk.sda_codes + blk.scl_codes):
        raise DumpError("sample code above %d-bit full scale" % blk.bits)


def parse_dump(text):
    """Return a list of Block, one per BUSCAP block; text outside blocks is ignored."""
    blocks, blk, hdr = [], None, None
    for ln, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if blk is None:
            # Only the exact opener "BUSCAP <version>" starts a block. The firmware's
            # status lines (BUSCAP,ARMED,... BUSCAP,SLOT,...) and any console noise
            # outside a block are ignored.
            m = _OPENER.match(line)
            if m:
                if m.group(1) != "1":
                    raise DumpError("line %d: unsupported dump version %r" % (ln, line))
                blk, hdr = Block(), {}
            continue
        if line.startswith("END"):
            try:
                end_n = int(line.split()[1])
            except (IndexError, ValueError):
                raise DumpError("line %d: bad END line" % ln)
            _finish(blk, hdr, end_n)
            blocks.append(blk)
            blk = hdr = None
        elif _SAMPLE.match(line):
            blk.sda_codes.append(int(line[:3], 16))
            blk.scl_codes.append(int(line[3:], 16))
        elif "=" in line:
            hdr.update({k: v.strip() for k, v in _KV.findall(line)})
        elif line:
            raise DumpError("line %d: unexpected %r inside block" % (ln, line))
    if blk is not None:
        raise DumpError("block without END")
    return blocks


# ------------------------------------------------------------ logic levels
def to_logic(mv, rate_hz):
    """Hysteresis (VIL/VIH) then a settle rule: runs shorter than the settle
    time (min 2 samples) are glitches and are absorbed by the previous level."""
    cur = 1 if mv[0] >= (V_IL_MV + V_IH_MV) / 2 else 0
    st = []
    for v in mv:
        if v < V_IL_MV:
            cur = 0
        elif v > V_IH_MV:
            cur = 1
        st.append(cur)
    minrun = max(2, math.ceil(rate_hz * SETTLE_US * 1e-6 - 1e-9))
    runs = []                         # [state, length]
    for s in st:
        if runs and runs[-1][0] == s:
            runs[-1][1] += 1
        else:
            runs.append([s, 1])
    out = []
    for k, (s, ln) in enumerate(runs):
        if 0 < k < len(runs) - 1 and ln < minrun and out:
            s = out[-1][0]
        if out and out[-1][0] == s:
            out[-1][1] += ln
        else:
            out.append([s, ln])
    res = []
    for s, ln in out:
        res.extend([s] * ln)
    return res


def _median(mv, a, b, trim):
    lo, hi = a + trim, b - trim
    if hi - lo < 1:
        lo, hi = a, b
    if hi <= lo:
        return float("nan")
    return statistics.median(mv[lo:hi])


def nearest_ref(mv, refs):
    if not refs or mv != mv:
        return None
    label = min(refs, key=lambda k: abs(refs[k] - mv))
    return label, mv - refs[label]


def _bitname(b):
    if b < 0:
        return "START hold"
    n, k = divmod(b, 9)
    return "byte %d bit %d%s" % (n, k, " (ACK slot)" if k == 8 else "")


# ---------------------------------------------------------------- analysis
def analyze(blk, refs=None):
    rate = blk.rate_hz
    n = blk.n

    def us(idx):
        return (idx - blk.trig) * 1e6 / rate

    sda_mv, scl_mv = blk.sda_mv, blk.scl_mv
    sda = to_logic(sda_mv, rate)
    scl = to_logic(scl_mv, rate)
    trim = max(2, math.ceil(rate * SETTLE_US * 1e-6 - 1e-9))
    res = {"cause": blk.cause, "events": [], "frames": [], "lows": [], "stretches": [],
           "holds": [], "alf": None, "misaligned": None, "at_trigger": None, "recover": None,
           "notes": [], "tx": blk.tx, "trig": blk.trig, "rate_hz": rate}
    events = res["events"]

    def ev(idx, kind, text, prio=5, **kw):
        d = {"idx": idx, "t_us": us(idx), "kind": kind, "text": text, "prio": prio}
        d.update(kw)
        events.append(d)
        return d

    if blk.cause == "RECOVER":
        _analyze_recover(blk, res, sda, scl, sda_mv, scl_mv, trim, refs, ev, us)
        _finalize(res)
        return res

    # pass 1: STARTs (to decide which one is ours)
    starts = [i for i in range(1, n)
              if scl[i - 1] and scl[i] and sda[i - 1] and not sda[i]]
    ours_idx = None
    if blk.tx is not None and blk.tx_start >= 0:
        m = math.ceil(OUR_WINDOW_MARGIN_US * 1e-6 * rate)
        lo = blk.tx_start - m
        hi = n if blk.tx_end < 0 else blk.tx_end + m   # no tx_end: still inside Wire.endTransmission
        cands = [(s_, _addr_at(s_, sda, scl)) for s_ in starts if lo <= s_ <= hi]
        if blk.cause == "ALF":
            # The frame open at the trigger is the one that lost: the last START
            # at or before it. Earlier queued frames in the window are not ours.
            cands = [c for c in cands if c[0] <= blk.trig]
        order = list(reversed(cands)) if blk.cause == "ALF" else cands
        for s_, a in order:
            if a == blk.tx[0]:
                ours_idx = s_
                break
        if ours_idx is None:
            # Arbitration lost inside the address byte: the wire equals ours up to the
            # bit where we sent 1 and it reads 0, then it is the winner's. A first
            # difference the other way (we drive 0, wire 1) cannot be us.
            for s_, a in reversed(cands):   # the latest candidate: the collision is the last frame
                if a is not None and _lost_in_byte(blk.tx[0], a):
                    ours_idx = s_
                    res["notes"].append("our address byte reads 0x%02X on the wire (we sent 0x%02X): "
                                        "arbitration lost inside the address" % (a, blk.tx[0]))
                    break
        if ours_idx is None:
            res["notes"].append("our frame not found on the wire: no START with address byte "
                                "0x%02X (or an AND-compatible one) between tx_start (%+.1f us) and %s"
                                % (blk.tx[0], us(blk.tx_start),
                                   "the end of the record" if blk.tx_end < 0
                                   else "tx_end (%+.1f us)" % us(blk.tx_end)))
    elif blk.tx is not None:
        res["notes"].append("tx_start=-1: our frame began outside the record")
    else:
        res["notes"].append("no own frame in this record: START origin unknown")

    # pass 2: frames
    frames, cur = [], None
    last_fall = None

    def close(end, kind):
        nonlocal cur
        # The SCL rise that precedes a STOP (SDA low) or a repeated START (SDA high),
        # directly after an ACK slot, is the set-up clock, not a data bit.
        if len(cur["bits"]) % 9 == 1 and cur["bits"][-1] == (0 if kind == "STOP" else 1):
            cur["bits"].pop()
            cur["rises"].pop()
        cur["end"], cur["end_kind"] = end, kind
        frames.append(cur)
        cur = None

    for i in range(1, n):
        if scl[i - 1] and scl[i]:
            if sda[i - 1] and not sda[i]:                      # START
                rep = cur is not None
                if rep:
                    close(i, "Sr")
                ours = None if blk.tx is None else (i == ours_idx)
                cur = {"start": i, "rep": rep, "ours": ours, "rises": [], "falls": [],
                       "bits": []}
                last_fall = None
                who = {True: "ours", False: "third party", None: "origin unknown"}[ours]
                ev(i, "Sr" if rep else "START",
                   "%s (%s)" % ("repeated START" if rep else "START", who),
                   prio=1, ours=ours)
            elif not sda[i - 1] and sda[i] and cur is not None:  # STOP
                ev(i, "STOP", "STOP", prio=1)
                close(i, "STOP")
                last_fall = None
        if cur is None:
            continue
        if not scl[i - 1] and scl[i]:                          # SCL rise: sample a bit
            if last_fall is not None:
                dur = (i - last_fall) * 1e6 / rate
                if dur > HALF_BIT_US + STRETCH_MARGIN_US:
                    mv = _median(scl_mv, last_fall, i, trim)
                    st = {"idx": last_fall, "t_us": us(last_fall), "dur_us": dur,
                          "extra_us": dur - HALF_BIT_US, "mv": mv,
                          "frame": len(frames), "slot": len(cur["falls"]) - 1,
                          "ref": nearest_ref(mv, refs)}
                    res["stretches"].append(st)
                    ev(last_fall, "STRETCH",
                       "SCL stretch: low %.1f us (%.1f us over %.0f); median %.0f mV%s"
                       % (dur, dur - HALF_BIT_US, HALF_BIT_US, mv, _refs_txt(st["ref"])),
                       prio=3)
            cur["rises"].append(i)
            cur["bits"].append(sda[i])
        elif scl[i - 1] and not scl[i]:                        # SCL fall
            cur["falls"].append(i)
            last_fall = i
    if cur is not None:
        close(n, "open")
        res["notes"].append("frame still open at the end of the record")

    for fi, fr in enumerate(frames):
        _analyze_frame(blk, res, fi, fr, sda, sda_mv, scl, trim, refs, ev, us)
    res["frames"] = frames

    # state at the trigger
    ev(blk.trig, "TRIGGER", "TRIGGER (%s)" % blk.cause, prio=0)
    at = None
    for fi, fr in enumerate(frames):
        if fr["start"] <= blk.trig < fr["end"]:
            cnt = len([f for f in fr["falls"] if f <= blk.trig])
            b = cnt - 1
            at = {"frame": fi, "ours": fr["ours"], "frame_bit": b,
                  "byte": b // 9 if b >= 0 else None, "bit": b % 9 if b >= 0 else None}
            break
    res["at_trigger"] = at
    if at:
        who = {True: "our frame", False: "third-party frame", None: "frame"}[at["ours"]]
        ev(blk.trig, "TRIGGER_BIT", "at trigger: %s, frame bit %s (%s)"
           % (who, at["frame_bit"] if at["frame_bit"] >= 0 else "-", _bitname(at["frame_bit"])),
           prio=0)
    else:
        ev(blk.trig, "TRIGGER_BIT", "at trigger: no frame in progress (bus idle or unknown)",
           prio=0)
    _finalize(res)
    return res


def _lost_in_byte(ours, wire):
    for k in range(7, -1, -1):
        o, w = (ours >> k) & 1, (wire >> k) & 1
        if o != w:
            return o == 1
    return True


def _addr_at(start, sda, scl):
    """The first byte (8 bits at the SCL rises) after a START, or None if cut short."""
    val, got = 0, 0
    for i in range(start + 1, len(sda)):
        if not scl[i - 1] and scl[i]:
            val = (val << 1) | sda[i]
            got += 1
            if got == 8:
                return val
    return None


def _refs_txt(r):
    return "" if r is None else "; nearest '%s' (%+.0f mV)" % r


def _finalize(res):
    res["events"].sort(key=lambda e: (e["idx"], e["prio"]))


def _analyze_frame(blk, res, fi, fr, sda, sda_mv, scl, trim, refs, ev, us):
    rate = blk.rate_hz
    bits, rises, falls = fr["bits"], fr["rises"], fr["falls"]
    ours = fr["ours"]
    exp = None
    if ours:
        exp = []
        for byte in blk.tx:
            exp.extend((byte >> (7 - k)) & 1 for k in range(8))
            exp.append(1)                                    # ACK slot: we release
    # bytes
    fr["bytes"] = []
    for bn in range((len(bits) + 8) // 9):
        chunk = bits[9 * bn:9 * bn + 9]
        if len(chunk) == 9:
            val = 0
            for x in chunk[:8]:
                val = (val << 1) | x
            ack = chunk[8] == 0
            idx = rises[9 * bn + 8]
            txt = "byte %d = 0x%02X %s" % (bn, val, "ACK" if ack else "NACK")
            if bn == 0:
                txt += "   (addr 0x%02X %s)" % (val >> 1, "R" if val & 1 else "W")
            fr["bytes"].append({"n": bn, "value": val, "ack": ack, "complete": True,
                                "idx": idx, "t_us": us(idx)})
        else:
            idx = rises[9 * bn + len(chunk) - 1]
            txt = "byte %d partial: bits %s" % (bn, "".join(str(x) for x in chunk))
            fr["bytes"].append({"n": bn, "bits": chunk, "complete": False, "idx": idx,
                                "t_us": us(idx)})
        ev(idx, "BYTE", txt, prio=4, frame=fi, byte=bn)
    if ours:
        sent = 9 * len(blk.tx)
        if len(bits) < sent and fr["end_kind"] != "open":
            res["notes"].append("our frame ended (%s) after %d of %d bits"
                                % (fr["end_kind"], len(bits), sent))
    # first wire/frame mismatch = the ALF bit
    alf_slot = None
    if exp is not None:
        misaligned = None
        for b in range(min(len(bits), len(exp))):
            if b % 9 != 8 and bits[b] != exp[b]:
                if exp[b]:
                    alf_slot = b
                else:
                    misaligned = b
                break
        if misaligned is not None:
            # We drove 0 and the wire reads 1: impossible on an open-drain bus,
            # so this is not an arbitration loss. The frame we compare against
            # is not ours (wrong START chosen) or the samples are mis-thresholded.
            b = misaligned
            res["misaligned"] = {"frame": fi, "frame_bit": b, "byte": b // 9, "bit": b % 9,
                                 "t_us": us(rises[b]), "idx": rises[b]}
            msg = ("frame/wire misaligned at frame bit %d (%s): our frame drives 0, wire is 1 "
                   "(impossible on open-drain); wrong START picked or bad threshold"
                   % (b, _bitname(b)))
            ev(rises[b], "MISALIGNED", msg, prio=2, frame=fi)
            res["notes"].append(msg)
        if alf_slot is not None:
            b = alf_slot
            what = "we sent 1, wire is 0 (another driver holds SDA low)"
            idx = rises[b]
            res["alf"] = {"frame": fi, "frame_bit": b, "byte": b // 9, "bit": b % 9,
                          "t_us": us(idx), "idx": idx, "sent": exp[b], "wire": bits[b]}
            ev(idx, "MISMATCH", "FIRST MISMATCH at frame bit %d (%s): %s"
               % (b, _bitname(b), what), prio=2, frame=fi)
            if exp[b]:
                lo = idx
                while lo > 0 and not sda[lo - 1]:
                    lo -= 1
                lo = max(lo, falls[b])           # earlier low bits were legitimately ours
                hi = idx
                while hi < len(sda) and not sda[hi]:
                    hi += 1
                mv = _median(sda_mv, lo, hi, trim)
                h = {"t_us": us(lo), "end_us": us(hi), "dur_us": (hi - lo) * 1e6 / rate,
                     "from_bit": b, "mv": mv, "ref": nearest_ref(mv, refs), "idx": lo}
                res["holds"].append(h)
                ev(lo, "HOLD", "SDA held low by other driver from frame bit %d for %.1f us "
                   "(we sent 1); median %.0f mV%s"
                   % (b, h["dur_us"], mv, _refs_txt(h["ref"])), prio=3)
    # low periods of SDA, split per bit slot (boundaries are SCL falls)
    bounds = [(-1, fr["start"], falls[0] if falls else fr["end"])]
    for b, f in enumerate(falls):
        bounds.append((b, f, falls[b + 1] if b + 1 < len(falls) else fr["end"]))
    for b, lo, hi in bounds:
        i = lo
        while i < hi:
            if sda[i]:
                i += 1
                continue
            j = i
            while j < hi and not sda[j]:
                j += 1
            if b >= 0 and i == lo and (j - i) * 1e6 / rate <= HOLD_TAIL_US:
                i = j
                continue
            who = _classify(b, ours, exp, alf_slot)
            mv = _median(sda_mv, i, j, trim)
            low = {"line": "SDA", "idx": i, "t_us": us(i), "end_us": us(j),
                   "dur_us": (j - i) * 1e6 / rate, "frame": fi, "slot": b,
                   "who": who, "mv": mv, "ref": nearest_ref(mv, refs)}
            res["lows"].append(low)
            ev(i, "LOW", "SDA low %.1f us  %s: %s; median %.0f mV%s"
               % (low["dur_us"], _bitname(b), who, mv, _refs_txt(low["ref"])), prio=6)
            i = j
    if not ours:
        _ack_holds(res, fr, fi, sda, sda_mv, trim, refs, ev, us, rate)
    for st in res["stretches"]:
        if st["frame"] == fi and "who" not in st:
            st["who"] = "clock stretch"
            res["lows"].append({"line": "SCL", "idx": st["idx"], "t_us": st["t_us"],
                                "end_us": st["t_us"] + st["dur_us"], "dur_us": st["dur_us"],
                                "frame": fi, "slot": st["slot"], "who": "clock stretch",
                                "mv": st["mv"], "ref": st["ref"]})


def _classify(b, ours, exp, alf_slot):
    if b < 0:
        return "master (START)"
    if b % 9 == 8:
        return "receiver ACK"
    if ours and exp is not None:
        if alf_slot is not None and b > alf_slot:
            return "other master data"       # we lost arbitration; we no longer drive
        if b < len(exp):
            return "master data" if exp[b] == 0 else "other driver"
        if b == len(exp):
            return "master (STOP set-up)"
    return "other master data"


def _ack_holds(res, fr, fi, sda, sda_mv, trim, refs, ev, us, rate):
    """SDA low continuously across >= 2 ACK slots in a frame that is not ours."""
    rises = fr["rises"]
    i = fr["start"]
    while i < fr["end"]:
        if sda[i]:
            i += 1
            continue
        j = i
        while j < fr["end"] and not sda[j]:
            j += 1
        acks = [b for b, r in enumerate(rises) if i <= r < j and b % 9 == 8]
        if len(acks) >= 2:
            mv = _median(sda_mv, i, j, trim)
            h = {"t_us": us(i), "end_us": us(j), "dur_us": (j - i) * 1e6 / rate,
                 "ack_slots": len(acks), "mv": mv, "ref": nearest_ref(mv, refs), "idx": i}
            res["holds"].append(h)
            ev(i, "HOLD", "SDA low %.1f us across %d ACK slots (all-zero bytes or held); "
               "median %.0f mV%s" % (h["dur_us"], len(acks), mv, _refs_txt(h["ref"])), prio=3)
        i = j


def _analyze_recover(blk, res, sda, scl, sda_mv, scl_mv, trim, refs, ev, us):
    rate, n = blk.rate_hz, blk.n
    clocks = [(i, sda[i]) for i in range(1, n) if not scl[i - 1] and scl[i]]
    stops = [i for i in range(1, n) if scl[i - 1] and scl[i] and not sda[i - 1] and sda[i]]
    if stops:       # the SCL rise that opens the high phase holding the STOP is STOP set-up
        pre = [c for c in clocks if c[0] < stops[0]]
        if pre:
            clocks.remove(pre[-1])
    starts = [i for i in range(1, n) if scl[i - 1] and scl[i] and sda[i - 1] and not sda[i]]
    ev(blk.trig, "TRIGGER", "TRIGGER (%s)" % blk.cause, prio=0)
    ev(0, "STATE", "record start: SDA=%d SCL=%d (%.0f / %.0f mV)"
       % (sda[0], scl[0], sda_mv[0], scl_mv[0]), prio=0)
    for k, (i, v) in enumerate(clocks):
        ev(i, "CLOCK", "clock %d: SCL rises, SDA reads %d" % (k + 1, v), prio=4)
    for i in starts:
        ev(i, "START", "START (SDA falls with SCL high; unexpected during recovery)", prio=1)
    for i in stops:
        ev(i, "STOP", "STOP", prio=1)
    i = 0
    while i < n:
        if sda[i]:
            i += 1
            continue
        j = i
        while j < n and not sda[j]:
            j += 1
        mv = _median(sda_mv, i, j, trim)
        low = {"line": "SDA", "idx": i, "t_us": us(i), "end_us": us(j),
               "dur_us": (j - i) * 1e6 / rate, "who": "recovery", "mv": mv,
               "ref": nearest_ref(mv, refs)}
        res["lows"].append(low)
        ev(i, "LOW", "SDA low %.1f us; median %.0f mV%s"
           % (low["dur_us"], mv, _refs_txt(low["ref"])), prio=6)
        i = j
    ev(n - 1, "STATE", "record end: SDA=%d SCL=%d (%.0f / %.0f mV)"
       % (sda[-1], scl[-1], sda_mv[-1], scl_mv[-1]), prio=9)
    res["recover"] = {
        "clocks": len(clocks),
        "sda_at_clocks": [v for _, v in clocks],
        "starts": len(starts),
        "stop": bool(stops), "stop_us": us(stops[0]) if stops else None,
        "initial": (sda[0], scl[0]), "final": (sda[-1], scl[-1]),
        "final_mv": (sda_mv[-1], scl_mv[-1]),
        "sda_stuck_low_at_end": not sda[-1],
        "scl_stuck_low_at_end": not scl[-1],
    }


# --------------------------------------------------------------- rendering
def render(res, blk=None, index=1):
    out = []
    hdr = "== block %d: cause=%s rate=%d Hz trig=%d" % (index, res["cause"], res["rate_hz"],
                                                         res["trig"])
    if blk is not None:
        hdr += " n=%d bits=%d" % (blk.n, blk.bits)
    out.append(hdr + " ==")
    if res["tx"] is not None:
        out.append("our frame: " + " ".join("%02X" % b for b in res["tx"]))
    for note in res["notes"]:
        out.append("note: " + note)
    for e in res["events"]:
        out.append("%+10.1f us  %s" % (e["t_us"], e["text"]))
    out.append("-- summary --")
    if res["recover"]:
        r = res["recover"]
        out.append("recovery: %d clocks, SDA read at each: %s"
                   % (r["clocks"], "".join(str(v) for v in r["sda_at_clocks"]) or "-"))
        out.append("recovery: STOP %s" % ("at %+.1f us" % r["stop_us"] if r["stop"]
                                          else "NOT seen"))
        out.append("recovery: final SDA=%d SCL=%d (%.0f / %.0f mV)%s"
                   % (r["final"][0], r["final"][1], r["final_mv"][0], r["final_mv"][1],
                      "  ** SDA still held low **" if r["sda_stuck_low_at_end"] else ""))
    else:
        a = res["alf"]
        if a:
            out.append("ALF bit index: frame bit %d = byte %d bit %d at %+.1f us "
                       "(we sent %d, wire %d)" % (a["frame_bit"], a["byte"], a["bit"], a["t_us"],
                                                  a["sent"], a["wire"]))
        elif res["misaligned"]:
            m = res["misaligned"]
            out.append("ALF bit index: frame/wire misaligned at frame bit %d (we drove 0, wire 1); "
                       "not an arbitration loss" % m["frame_bit"])
        elif res["tx"] is not None:
            out.append("ALF bit index: no wire/frame mismatch found")
        t = res["at_trigger"]
        if t:
            out.append("at trigger: frame bit %d (%s)" % (t["frame_bit"],
                                                          _bitname(t["frame_bit"])))
        for h in res["holds"]:
            out.append("hold: %+.1f..%+.1f us (%.1f us) %.0f mV%s"
                       % (h["t_us"], h["end_us"], h["dur_us"], h["mv"], _refs_txt(h["ref"])))
    return "\n".join(out)


def decode_text(text, refs=None):
    return [(b, analyze(b, refs)) for b in parse_dump(text)]


def main(argv=None):
    ap = argparse.ArgumentParser(description="Decode a Xenomorpher BUSCAP 1 bus capture.")
    ap.add_argument("file", nargs="?", default="-", help="dump file, or - for stdin")
    ap.add_argument("--refs", help="JSON {label: mV} reference low levels (bench gate G3)")
    args = ap.parse_args(argv)
    try:
        refs = None
        if args.refs:
            with open(args.refs) as f:
                refs = {str(k): float(v) for k, v in json.load(f).items()}
        if args.file == "-":
            text = sys.stdin.read()
        else:
            with open(args.file) as f:
                text = f.read()
        decoded = decode_text(text, refs)
        if not decoded:
            raise DumpError("no BUSCAP block found")
    except (DumpError, OSError, ValueError) as e:
        print("buscap: %s" % e, file=sys.stderr)
        return 2
    print("\n\n".join(render(r, b, i + 1) for i, (b, r) in enumerate(decoded)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
