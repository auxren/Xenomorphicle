# G-251e: 251e isolation (2026-12-04)

Build 2884ff17. Captain MIDI with bus thru ON (Oren playing the LinnStrument), capture armed on ALF.

| Bus | bus-MIDI frames | ALFs | holder |
|---|---|---|---|
| with the 251e (bench1204b/alf1) | 7 | 5 | byte 4 bit 7, ~300 mV, released after 1 clock |
| without the 251e (04-alf-*) | ~80 in 2 min | 41 (46-5) | byte 4 bit 7, 303 mV, released after 1 clock |

Result: the ALFs continue without the 251e, with the identical signature: NOT the 251e.
The earlier "3.3 V device behind a shifter" inference is withdrawn: a single 5 V C8051 sinking
the whole pull-up current can sit near 300 mV; the 6 mV reference is all modules ACKing in
parallel. Remaining candidates: the other bus members (272e 5E, 259e 28, others).
All stuck events in the log are limbo=1. Four extra stuck events around the case power cycle
scrolled out of the 8-entry log (limbo unknown). q5E/q28 answered without the 251e; q5C answered
after the replug. Qp byte-identical at the end (09-end.txt). Capture left disarmed and freed.
