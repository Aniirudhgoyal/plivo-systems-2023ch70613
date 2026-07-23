# NOTES

The receiver forwards every not-yet-seen frame to the player the instant any
copy arrives (the player records only the first arrival per seq, so the
optimal jitter buffer is no buffer), and every frame gets exactly one extra
copy through the relay, placed adaptively: an immediate standalone duplicate
when the deadline is jitter-tight (K=0), otherwise a copy lagged K frames,
with K = clamp(⌊(DELAY_MS − p99 − margin)/20ms⌋, 0, 4). The p99 one-way
delay is measured live by the receiver against each packet's true launch
time and reported to the sender in a 12-byte feedback packet every 250 ms,
together with a latched burst flag and the receiver's exact feedback byte
count. When bursts are flagged, the lagged copy travels as its own packet
(two packets per slot advance the relay's per-packet Gilbert-Elliott state
twice as fast, doubling effective spacing) and the lateness margin drops to
zero, trading a rarely-late backup for burst escape. A pacer keeps total
relay bytes — 3-byte headers (u16 seq + lag byte) and feedback included —
at 1.995× of the 160 B/frame raw stream against the 2.0× cap, skipping one
frame's extra copy when short so the sacrifice lands on isolated frames
rather than adding lag to all later ones. Wire format: u16 seq | u8
back/lag | one or two 160-byte frames; the receiver unwraps seq against the
highest frame seen, so any run duration works.

**Grade at --delay_ms 100.** On the practice profiles this gives ~0.1–0.7%
misses at 1.995×, and it passes gentle-burst and +60 ms-spike stress
profiles 18/18 across seeds; at 7% loss (our harder "unseen simulator") it
holds a ~0.8% mean, right at the two-copy floor.

What breaks it: sustained random loss ≳ 8% (the two-copy floor q² plus
skip tax crosses 1% regardless of delay), bursts with p_loss_in_burst ≳ 0.7
and mean length ≳ 4 packets (escaping them needs ~100 ms of spacing, i.e. a
~150 ms deadline), and any profile whose p99 one-way delay exceeds ~95 ms,
because then the primary path itself is late at 100 ms.
