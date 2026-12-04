# Bus holder isolation (2026-12-04, G-251e / G-isolate)

The ALF signature is the same in every run: our cmd 0x0F bus-MIDI frame loses arbitration at
frame bit 43 = bit 7 of the 0x0F command byte; one other driver holds SDA low at ~300 mV with SCL
high and releases after exactly one recovery clock (early ACK: it counted one clock too many).

| Configuration | Traffic | ALFs | Holder level |
|---|---|---|---|
| all modules (bench1204b/alf1) | Captain bus thru | ~2% of frames | ~300 mV |
| 251e out (g251e/) | Captain bus thru, ~1800 frames | 41 | 303 mV |
| 272e out (iso272/) | Captain bus thru | 7 in a short burst | 297 mV |
| 272e out, LinnStrument unplugged (notes/) | 40 Xeno note frames, 1.5 s apart, bus otherwise idle | 2 / 40 | 306 mV |
| 259e out (iso259/) | 40 Xeno note frames, same | 1 / 40 | 310 mV |

Conclusions: not the 251e, 272e or 259e; not data volume or MIDI content (the failing bit is in the
command byte, before the MIDI bytes; sparse frames fail at the same per-frame rate). Remaining bus
members: 227e, 267e, 257e, Studio H CSR. midi_tx in `b` is the TX ring high-water mark, not a count.
| 227e out (iso227/) | 40 Xeno note frames, bus otherwise idle | 1 / 40 | 323 mV |

The WPM was never on the bus (Oren; `b` wpm=absent). Remaining: 267e, 257e, Studio H CSR.
| Studio H CSR out (isocsr/) | 160 Xeno note frames (40 + 120), bus otherwise idle | **0 / 160** | - |
| Studio H CSR back in (isocsr/) | 40 Xeno note frames | 0 / 40 | - |

Sparse totals: CSR in 4/160 (2.5| Studio H CSR out (isocsr/) | 160 Xeno note frames (40 + 120), bus otherwise idle | **0 / 160** | - |
| Studio H CSR back in (isocsr/) | 40 Xeno note frames | 0 / 40 | - |

Sparse totals: CSR in 4/160 (2.5 percent), CSR out 0/160. Suggestive of the CSR (one-sided
Fisher p about 0.06), not yet conclusive; the CSR-in run right after its replug did not reproduce.
The one ALF caught in isocsr/ is the q28 (A0) check during module power-up, not the 0x0F signature.
| CSR in, remote ON (csrin/) | 200 Xeno note frames | 7 / 200 | 306 mV |
| CSR in, remote OFF (csroff/) | 200 Xeno note frames | 4 / 200 | 306 mV |

CSR remote enable does not matter (the earlier clean 0/40 with remote off was chance, p about 1/3).
Sparse totals: CSR plugged in 15/560 (2.7 percent); CSR unplugged 0/160 (chance about 1 in 80).
| CSR out, run 2 (csrout2/) | 200 frames, 1.5 s | 0 / 200 | - |
| CSR out (bulk-csrout/) | 2,500 frames, 0.25 s | 0 / 2,500 | - |
| CSR in (bulk-csrin/) | 2,500 frames, 0.25 s | 50 / 2,500 | 310-316 mV |

Conclusion: the Studio H CSR. See CSR-early-ACK-report.md.
