"""Tests for the bus capture decoder.  Run: cd tools/buscap && python3 -m unittest -v"""
import json
import os
import subprocess
import sys
import tempfile
import unittest

import buscap
import synth

HERE = os.path.dirname(os.path.abspath(__file__))
OTHER_ALF4 = [0x06, 0x00, 0x22, 0x14, 0xFF]     # 0x08 vs 0x06: first differ at frame bit 4


def decode(text, refs=None):
    out = buscap.decode_text(text, refs)
    return out[0][1] if len(out) == 1 else [r for _, r in out]


def kinds(res):
    return [e["kind"] for e in res["events"]]


def ev(res, kind):
    return [e for e in res["events"] if e["kind"] == kind]


class Parse(unittest.TestCase):
    def test_header_and_codes(self):
        text, bus, _ = synth.clean_frame()
        blk = buscap.parse_dump(text)[0]
        self.assertEqual((blk.rate_hz, blk.bits, blk.n, blk.cause), (1000000, 10, 4096, "MANUAL"))
        self.assertEqual(blk.tx, synth.TX)
        self.assertEqual(blk.tx_start, bus.idx(synth.T0 - 3))
        self.assertAlmostEqual(blk.sda_mv[0], 3300, delta=4)       # idle bus reads high
        self.assertEqual(blk.extra["msr"], "00000000")

    def test_end_count_validated(self):
        text, _, _ = synth.clean_frame()
        with self.assertRaises(buscap.DumpError):
            buscap.parse_dump(text.replace("END 4096", "END 4095"))
        with self.assertRaises(buscap.DumpError):
            buscap.parse_dump(text.replace("\nEND 4096", ""))
        with self.assertRaises(buscap.DumpError):
            buscap.parse_dump(text.replace("BUSCAP 1", "BUSCAP 2"))

    def test_unknown_keys_ignored(self):
        bus = synth.Bus()
        f = bus.master_frame(synth.T0, synth.TX)
        text = bus.dump(f["t_stop"] + 40, cause="MANUAL", tx=synth.TX,
                        tx_start_us=synth.T0 - 3, extra="future=7 name=a_b")
        base = decode(synth.clean_frame()[0])
        res = decode(text)
        self.assertEqual([b["value"] for b in res["frames"][0]["bytes"]], synth.TX)
        self.assertEqual(len(res["events"]), len(base["events"]))
        self.assertEqual(buscap.parse_dump(text)[0].extra["future"], "7")

    def test_two_blocks_one_input(self):
        a = synth.alf_frame(4, OTHER_ALF4)[0]
        b = synth.recover_record()[0]
        res = decode(a + "console noise\n" + b)
        self.assertEqual(len(res), 2)
        self.assertEqual([r["cause"] for r in res], ["ALF", "RECOVER"])
        self.assertEqual(res[0]["alf"]["frame_bit"], 4)
        self.assertEqual(res[1]["recover"]["clocks"], 9)


class CleanFrame(unittest.TestCase):
    def setUp(self):
        text, self.bus, self.f = synth.clean_frame()
        self.res = decode(text)
        self.trig = self.bus.idx(self.f["t_stop"] + 40)

    def test_bytes_acks_and_stop(self):
        fr = self.res["frames"][0]
        self.assertTrue(fr["ours"])
        self.assertEqual([b["value"] for b in fr["bytes"]], synth.TX)
        self.assertTrue(all(b["ack"] and b["complete"] for b in fr["bytes"]))
        self.assertEqual(fr["end_kind"], "STOP")
        self.assertEqual(kinds(self.res).count("START"), 1)
        self.assertIsNone(self.res["alf"])
        self.assertEqual(self.res["stretches"], [])
        self.assertEqual(self.res["notes"], [])

    def test_times_relative_to_trigger(self):
        start = ev(self.res, "START")[0]
        stop = ev(self.res, "STOP")[0]
        self.assertAlmostEqual(start["t_us"], synth.T0 - (self.f["t_stop"] + 40), delta=2)
        self.assertAlmostEqual(stop["t_us"], -40, delta=2)
        self.assertAlmostEqual(ev(self.res, "TRIGGER")[0]["t_us"], 0)

    def test_receiver_ack_and_our_driver_levels(self):
        lows = [l for l in self.res["lows"] if l["line"] == "SDA"]
        acks = [l for l in lows if l["who"] == "receiver ACK"]
        mine = [l for l in lows if l["who"] == "master data"]
        self.assertEqual(len(acks), 5)
        self.assertTrue(mine)
        for l in acks:
            self.assertAlmostEqual(l["mv"], synth.C8051_MV, delta=10)
        for l in mine:
            self.assertAlmostEqual(l["mv"], synth.OURS_MV, delta=10)
        self.assertFalse([l for l in lows if l["who"] in ("other driver", "other master data")])

    def test_nack(self):
        bus = synth.Bus()
        f = bus.master_frame(synth.T0, synth.TX, acks=[True] * 4 + [False])
        res = decode(bus.dump(f["t_stop"] + 40, cause="MANUAL", tx=synth.TX,
                              tx_start_us=synth.T0 - 3))
        self.assertEqual([b["ack"] for b in res["frames"][0]["bytes"]], [True] * 4 + [False])
        self.assertIn("NACK", [e["text"] for e in ev(res, "BYTE")][-1])


class Stretch(unittest.TestCase):
    def test_scl_stretch_found(self):
        text, bus = synth.stretch_frame(slot=17, extra_us=12.0)
        res = decode(text)
        self.assertEqual(len(res["stretches"]), 1)
        st = res["stretches"][0]
        self.assertEqual(st["slot"], 17)
        self.assertAlmostEqual(st["extra_us"], 12.0, delta=1.5)
        self.assertAlmostEqual(st["mv"], synth.C8051_MV, delta=15)
        self.assertEqual([b["value"] for b in res["frames"][0]["bytes"]], synth.TX)
        self.assertEqual(
            [l["who"] for l in res["lows"] if l["line"] == "SCL"], ["clock stretch"])

    def test_normal_clock_is_not_a_stretch(self):
        self.assertEqual(decode(synth.clean_frame()[0])["stretches"], [])


class ThirdPartyStart(unittest.TestCase):
    def test_repeated_start_mid_frame(self):
        text, bus = synth.thirdparty_start_frame(slot=4)
        res = decode(text)
        self.assertEqual(kinds(res).count("START"), 1)
        self.assertEqual(kinds(res).count("Sr"), 1)
        self.assertTrue(res["frames"][0]["ours"])
        self.assertFalse(res["frames"][1]["ours"])
        self.assertIn("(ours)", ev(res, "START")[0]["text"])
        self.assertIn("(third party)", ev(res, "Sr")[0]["text"])
        a4 = synth.T0 + 5 + 40
        self.assertAlmostEqual(ev(res, "Sr")[0]["idx"], bus.idx(a4 + 7), delta=2)
        self.assertIsNone(res["alf"])
        self.assertTrue(any("our frame ended (Sr)" in n for n in res["notes"]))


class Alf(unittest.TestCase):
    """The ALF bit index must be exact: frame bit b = byte b//9 bit b%9."""

    def check(self, slot, other, byte, bit):
        text, bus = synth.alf_frame(slot, other)
        res = decode(text)
        a = res["alf"]
        self.assertEqual((a["frame_bit"], a["byte"], a["bit"]), (slot, byte, bit))
        self.assertEqual((a["sent"], a["wire"]), (1, 0))
        # at the trigger (3 bit times later)
        t = res["at_trigger"]
        self.assertEqual(t["frame_bit"], slot + 3)
        self.assertEqual((t["byte"], t["bit"]), divmod(slot + 3, 9))
        # the hold is the other driver's level, not ours
        self.assertEqual(len(res["holds"]), 1)
        self.assertAlmostEqual(res["holds"][0]["mv"], synth.THIRD_MV, delta=12)
        who = {l["slot"]: l["who"] for l in res["lows"] if l["line"] == "SDA"}
        self.assertEqual(who[slot], "other driver")
        return res

    def test_first_byte_bit4(self):
        self.check(4, OTHER_ALF4, 0, 4)

    def test_very_first_address_bit(self):
        tx_msb = [0x88, 0x00]          # we send address 0x88 (MSB 1); other sends 0x08
        bus = synth.Bus()
        bus.master_frame(synth.T0, tx_msb, until_slot=1)
        bus.master_frame(synth.T0, [0x08, 0x00], drive_mv=synth.THIRD_MV)
        res = decode(bus.dump(synth.T0 + 30, cause="ALF", tx=tx_msb, tx_start_us=synth.T0 - 3))
        self.assertEqual((res["alf"]["frame_bit"], res["alf"]["byte"], res["alf"]["bit"]),
                         (0, 0, 0))

    def test_first_bit_of_second_byte_is_frame_bit_9(self):
        tx = [0x08, 0x80, 0x22]
        bus = synth.Bus()
        bus.master_frame(synth.T0, tx, until_slot=10)
        bus.master_frame(synth.T0, [0x08, 0x00, 0x22], drive_mv=synth.THIRD_MV)
        res = decode(bus.dump(synth.T0 + 130, cause="ALF", tx=tx, tx_start_us=synth.T0 - 3))
        self.assertEqual((res["alf"]["frame_bit"], res["alf"]["byte"], res["alf"]["bit"]),
                         (9, 1, 0))

    def test_third_byte_bit6_is_frame_bit_24(self):
        res = self.check(24, [0x08, 0x00, 0x20, 0x14, 0xFF], 2, 6)
        self.assertEqual(res["alf"]["byte"] * 9 + res["alf"]["bit"], 24)

    def test_last_data_bit_of_a_byte(self):
        tx = [0x08, 0x01]              # bit 7 of byte 1 is a 1; other sends 0
        bus = synth.Bus()
        bus.master_frame(synth.T0, tx, until_slot=17)
        bus.master_frame(synth.T0, [0x08, 0x00], drive_mv=synth.THIRD_MV)
        res = decode(bus.dump(synth.T0 + 200, cause="ALF", tx=tx, tx_start_us=synth.T0 - 3))
        self.assertEqual((res["alf"]["frame_bit"], res["alf"]["byte"], res["alf"]["bit"]),
                         (16, 1, 7))

    def test_report_text_names_byte_and_bit(self):
        text, _ = synth.alf_frame(24, [0x08, 0x00, 0x20, 0x14, 0xFF])
        blk, res = buscap.decode_text(text)[0]
        out = buscap.render(res, blk)
        self.assertIn("ALF bit index: frame bit 24 = byte 2 bit 6", out)
        self.assertIn("at trigger: frame bit 27 (byte 3 bit 0)", out)

    def test_other_driver_levels_are_third_party_after_loss(self):
        text, _ = synth.alf_frame(4, OTHER_ALF4)
        res = decode(text)
        later = [l for l in res["lows"] if l["line"] == "SDA" and l["slot"] > 4
                 and l["slot"] % 9 != 8]
        self.assertTrue(later)
        self.assertTrue(all(l["who"] == "other master data" for l in later))


class Recover(unittest.TestCase):
    def test_clocks_stop_final_state(self):
        res = decode(synth.recover_record()[0])
        r = res["recover"]
        self.assertEqual(r["clocks"], 9)
        self.assertEqual(r["sda_at_clocks"], [0] * 6 + [1] * 3)    # stuck C8051 lets go
        self.assertTrue(r["stop"])
        self.assertAlmostEqual(r["stop_us"], 98, delta=3)
        self.assertEqual(r["final"], (1, 1))
        self.assertEqual(r["initial"], (0, 1))
        self.assertFalse(r["sda_stuck_low_at_end"])
        self.assertEqual(r["starts"], 0)
        low = [l for l in res["lows"] if l["line"] == "SDA"][0]
        self.assertAlmostEqual(low["mv"], synth.C8051_MV, delta=10)

    def test_slave_never_releases(self):
        res = decode(synth.recover_record(never_release=True)[0])
        r = res["recover"]
        self.assertEqual(r["clocks"], 9)
        self.assertFalse(r["stop"])
        self.assertTrue(r["sda_stuck_low_at_end"])
        blk, rr = buscap.decode_text(synth.recover_record(never_release=True)[0])[0]
        self.assertIn("SDA still held low", buscap.render(rr, blk))


class Robustness(unittest.TestCase):
    def test_noise_and_glitches_do_not_change_the_decode(self):
        clean = decode(synth.alf_frame(4, OTHER_ALF4)[0])
        text, bus = synth.alf_frame(4, OTHER_ALF4, noise_mv=25.0, seed=7)
        bus.glitches = [("sda", bus.idx(synth.T0 + 61), 3000),     # spike inside a low
                        ("sda", bus.idx(synth.T0 + 200), 100),      # dip inside a high
                        ("scl", bus.idx(synth.T0 + 87), 2800)]      # spike on SCL
        text = bus.dump(bus.idx(0) + 2978, cause="ALF", tx=synth.TX, tx_start_us=synth.T0 - 3)
        noisy = decode(text)
        self.assertEqual([b["value"] for b in noisy["frames"][0]["bytes"]],
                         [b["value"] for b in clean["frames"][0]["bytes"]])
        self.assertEqual(noisy["alf"]["frame_bit"], 4)
        self.assertEqual(kinds(noisy).count("START"), 1)
        self.assertEqual(noisy["stretches"], [])

    def test_noise_only_clean_frame(self):
        text, _, _ = synth.clean_frame(noise_mv=40.0, seed=3)
        res = decode(text)
        self.assertEqual([b["value"] for b in res["frames"][0]["bytes"]], synth.TX)
        self.assertEqual(len(res["frames"]), 1)

    def test_slow_rise_and_coarse_adc(self):
        text, _, _ = synth.clean_frame(rate_hz=500000, bits=8, tau_us=0.9, noise_mv=20.0)
        res = decode(text)
        self.assertEqual([b["value"] for b in res["frames"][0]["bytes"]], synth.TX)
        self.assertEqual(res["frames"][0]["end_kind"], "STOP")

    def test_12_bit(self):
        text, _, _ = synth.clean_frame(bits=12)
        self.assertEqual([b["value"] for b in decode(text)["frames"][0]["bytes"]], synth.TX)

    def test_tx_start_outside_record_means_third_party(self):
        bus = synth.Bus()
        f = bus.master_frame(synth.T0, synth.TX)
        res = decode(bus.dump(f["t_stop"] + 40, cause="ALF", tx=synth.TX, tx_start_us=None))
        self.assertFalse(res["frames"][0]["ours"])
        self.assertIn("(third party)", ev(res, "START")[0]["text"])
        self.assertIsNone(res["alf"])

    def test_our_start_only_if_near_tx_start(self):
        bus = synth.Bus()
        f = bus.master_frame(synth.T0, synth.TX)
        res = decode(bus.dump(f["t_stop"] + 40, cause="ALF", tx=synth.TX,
                              tx_start_us=synth.T0 - 800, tx_end_us=synth.T0 - 780))
        self.assertFalse(res["frames"][0]["ours"])


class ConsoleNoise(unittest.TestCase):
    def test_status_lines_around_two_dumps_are_ignored(self):
        d1, _, _ = synth.clean_frame()
        d2, _ = synth.alf_frame(4, OTHER_ALF4)
        log = ("pew!\r\n"
               "BUSCAP,ARMED,ALF,rate_hz=1000000,bits=12,adck_hz=10000000,conv_ns=868,dma_ch=3\r\n"
               "BUSCAP,STATUS,armed=ALF,phase=run,rate_hz=1000000,bits=12,etc_err=0,dma_err=0,ring=1,slots=1\r\n"
               "xeno> heap free 123456\r\n"
               + d1.replace("\n", "\r\n") +
               "BUSCAP,SLOT,0,cause=ALF,age_ms=10,n=4096,trig=3000,post=1096,post_exp=1096,tx_start=2900,overruns=0,late=0\r\n"
               "BUSCAP,PAD,sda=1,scl=1\r\n"
               "BUSCAP,NONE\r\n"
               "BUSCAP,TRIG,MANUAL\r\n"
               "BUSCAP,DISARMED\r\n"
               + d2.replace("\n", "\r\n") +
               "BUSCAP,ERR,busy (armed=ALF phase=run)\r\n")
        out = buscap.decode_text(log)
        self.assertEqual(len(out), 2)
        self.assertEqual([r["cause"] for _, r in out], ["MANUAL", "ALF"])

    def test_unknown_version_still_rejected(self):
        with self.assertRaises(buscap.DumpError):
            buscap.parse_dump("BUSCAP 2\n")


class OursStart(unittest.TestCase):
    def test_queued_collision_third_party_frame_first(self):
        # tx_start is stamped before Wire's idle wait: a third-party frame lies inside
        # [tx_start, tx_end] ahead of ours. Its address byte is not ours.
        bus = synth.Bus()
        third = bus.master_frame(300.0, [0x20, 0x00, 0x11], drive_mv=synth.THIRD_MV)
        bus.master_frame(synth.T0, synth.TX, until_slot=5)
        bus.master_frame(synth.T0, OTHER_ALF4, drive_mv=synth.THIRD_MV)
        trig = synth.T0 + 5 + 10 * 7 + 3
        res = decode(bus.dump(trig, cause="ALF", tx=synth.TX, tx_start_us=250.0,
                              tx_end_us=trig + 20))
        self.assertGreater(third["t_stop"], 300.0)
        self.assertEqual([f["ours"] for f in res["frames"]], [False, True])
        self.assertEqual(res["alf"]["frame_bit"], 4)
        self.assertEqual(res["alf"]["frame"], 1)
        self.assertIsNone(res["misaligned"])

    def test_queued_collision_earlier_frame_has_compatible_address(self):
        # Earlier frame 0x02 satisfies "first diff = ours 1 / wire 0" against our 0x08
        # too; the frame open at the trigger is the one that lost.
        bus = synth.Bus()
        bus.master_frame(300.0, [0x02, 0x00, 0x11], drive_mv=synth.THIRD_MV)
        bus.master_frame(synth.T0, synth.TX, until_slot=5)
        bus.master_frame(synth.T0, OTHER_ALF4, drive_mv=synth.THIRD_MV)
        trig = synth.T0 + 5 + 10 * 7 + 3
        res = decode(bus.dump(trig, cause="ALF", tx=synth.TX, tx_start_us=250.0,
                              tx_end_us=trig + 20))
        self.assertEqual([f["ours"] for f in res["frames"]], [False, True])
        self.assertEqual(res["alf"]["frame"], 1)
        self.assertEqual(res["alf"]["frame_bit"], 4)

    def test_earlier_same_address_frame_is_not_ours_for_alf(self):
        bus = synth.Bus()
        bus.master_frame(300.0, synth.TX, drive_mv=synth.THIRD_MV)
        bus.master_frame(synth.T0, synth.TX, until_slot=40)
        bus.master_frame(synth.T0, [0x08, 0x00, 0x22, 0x14, 0xFF], drive_mv=synth.THIRD_MV)
        trig = synth.T0 + 5 + 10 * 42 + 3
        res = decode(bus.dump(trig, cause="ALF", tx=synth.TX, tx_start_us=250.0,
                              tx_end_us=trig + 20))
        self.assertEqual([f["ours"] for f in res["frames"]], [False, True])

    def test_third_party_start_with_other_address_is_not_ours(self):
        # Our frame never reached the wire; a third party starts 10 us after tx_start.
        bus = synth.Bus()
        bus.master_frame(synth.T0 + 10.0, [0x0C, 0x00, 0x22, 0x14, 0xFF], drive_mv=synth.THIRD_MV)
        res = decode(bus.dump(synth.T0 + 5 + 10 * 8 + 10, cause="ALF", tx=synth.TX,
                              tx_start_us=synth.T0, tx_end_us=synth.T0 + 700))
        self.assertFalse(res["frames"][0]["ours"])
        self.assertIsNone(res["alf"])
        self.assertTrue(any("our frame not found on the wire" in n for n in res["notes"]))

    def test_our_frame_lost_entirely(self):
        bus = synth.Bus()
        bus.master_frame(100.0, [0x20, 0x00], drive_mv=synth.THIRD_MV)   # before the window
        res = decode(bus.dump(synth.T0 + 400, cause="OWNTX", tx=synth.TX, tx_start_us=synth.T0,
                              tx_end_us=synth.T0 + 300))
        self.assertTrue(all(not f["ours"] for f in res["frames"]))
        self.assertIsNone(res["alf"])
        self.assertTrue(any("our frame not found on the wire" in n for n in res["notes"]))

    def test_same_address_third_frame_with_a_one_where_we_drive_zero_is_misaligned(self):
        # Same address byte, so it is taken as ours; a 1 where we drive 0 is not an ALF.
        bus = synth.Bus()
        bus.master_frame(synth.T0 + 10.0, [0x08, 0x04, 0x22, 0x14, 0xFF], drive_mv=synth.THIRD_MV)
        res = decode(bus.dump(synth.T0 + 5 + 10 * 16 + 10, cause="ALF", tx=synth.TX,
                              tx_start_us=synth.T0, tx_end_us=synth.T0 + 700))
        self.assertIsNone(res["alf"])
        self.assertEqual(res["misaligned"]["frame_bit"], 14)
        txt = "\n".join(e["text"] for e in res["events"])
        self.assertIn("misaligned", txt)
        self.assertNotIn("FIRST MISMATCH", txt)

    def test_start_after_tx_end_is_not_ours(self):
        bus = synth.Bus()
        f = bus.master_frame(synth.T0 + 60.0, synth.TX)
        res = decode(bus.dump(f["t_stop"] + 40, cause="MANUAL", tx=synth.TX,
                              tx_start_us=synth.T0, tx_end_us=synth.T0 + 20))
        self.assertFalse(res["frames"][0]["ours"])


class Refs(unittest.TestCase):
    REFS = {"ours": 60, "c8051": 250, "third": 120}

    def test_nearest_label_and_distance(self):
        res = decode(synth.alf_frame(4, OTHER_ALF4)[0], self.REFS)
        h = res["holds"][0]
        self.assertEqual(h["ref"][0], "third")
        self.assertLess(abs(h["ref"][1]), 12)
        ack = [l for l in res["lows"] if l["who"] == "receiver ACK"][0]
        self.assertEqual(ack["ref"][0], "c8051")
        mine = [l for l in res["lows"] if l["who"] == "master data"][0]
        self.assertEqual(mine["ref"][0], "ours")

    def test_nearest_ref_function(self):
        self.assertEqual(buscap.nearest_ref(180, {"a": 100, "b": 300}), ("a", 80))
        self.assertIsNone(buscap.nearest_ref(180, None))

    def test_text_shows_label(self):
        text, _, _ = synth.clean_frame()
        blk, res = buscap.decode_text(text, self.REFS)[0]
        self.assertIn("nearest 'c8051'", buscap.render(res, blk))


class Cli(unittest.TestCase):
    def run_cli(self, args, stdin=None):
        return subprocess.run([sys.executable, os.path.join(HERE, "buscap.py")] + args,
                              input=stdin, capture_output=True, text=True, cwd=tempfile.gettempdir())

    def test_file_refs_and_stdin(self):
        text = synth.alf_frame(24, [0x08, 0x00, 0x20, 0x14, 0xFF])[0] + synth.recover_record()[0]
        with tempfile.TemporaryDirectory() as d:
            dump, refs = os.path.join(d, "alf.txt"), os.path.join(d, "refs.json")
            with open(dump, "w") as f:
                f.write(text)
            with open(refs, "w") as f:
                json.dump({"ours": 60, "c8051": 250, "third": 120}, f)
            r = self.run_cli([dump, "--refs", refs])
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn("== block 1: cause=ALF", r.stdout)
            self.assertIn("== block 2: cause=RECOVER", r.stdout)
            self.assertIn("ALF bit index: frame bit 24 = byte 2 bit 6", r.stdout)
            self.assertIn("nearest 'third'", r.stdout)
            self.assertIn("recovery: 9 clocks", r.stdout)
            s = self.run_cli(["-"], stdin=text)
            self.assertEqual(s.returncode, 0, s.stderr)
            self.assertIn("frame bit 24", s.stdout)
            s2 = self.run_cli([], stdin=text)
            self.assertEqual(s2.stdout, s.stdout)

    def test_bad_input_exits_2(self):
        r = self.run_cli(["-"], stdin="BUSCAP 1\nrate_hz=1\n")
        self.assertEqual(r.returncode, 2)
        self.assertIn("buscap:", r.stderr)


if __name__ == "__main__":
    unittest.main()
