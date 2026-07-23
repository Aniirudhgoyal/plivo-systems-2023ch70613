# The Flaky Network — submission (2023CH70613)

Real-time 160 B / 20 ms frame stream over a hostile UDP relay (drops, jitter,
reordering, duplicates), delivered under a deadline with ≤ 1% misses and
≤ 2.0× bandwidth. Sender/receiver in C++17, POSIX sockets only.

**Grade at `--delay_ms 100`** (see `NOTES.md`).

## Build & run

```bash
make                                   # -> ./sender ./receiver
python3 run.py --profile profiles/A.json --delay_ms 100
python3 stress_matrix.py               # full profile x delay x seed sweep
```

## Layout

| path | what |
|---|---|
| `sender.cpp` | adaptive redundancy: immediate duplicate / lagged piggyback / standalone burst-mode copies, K driven by receiver telemetry, 1.995× byte pacer |
| `receiver.cpp` | forward-at-once (player records first arrival — no jitter buffer beats the deadline itself), p99 delay + burst telemetry every 250 ms |
| `Makefile` | `make` → `./sender`, `./receiver` |
| `NOTES.md` | design in ≤ 10 sentences, stated grading delay, what breaks it |
| `RUNLOG.md` | **graded** — every experiment with miss %, overhead, what changed and why |
| `SUMMARY.html` | architecture deep-dive (open in a browser) |
| `stress_matrix.py`, `stress_results.md` | 35-run robustness sweep (bursts, spikes, 7% loss × 3 seeds) |
| `profiles/` | practice A/B + our stress profiles (C_burst, C2_gentle_burst, D_spike, E_bplus) |
| `baseline/` | original naive C handout, kept for reference |
| `run.py`, `relay.py`, `endpoints.py`, `common.py`, `score.py` | harness — unmodified |

Results at 100 ms: A 0.07–0.27%, B 0.33–0.73%, gentle bursts 9/9 VALID,
+60 ms spikes 9/9 VALID, 7%-loss 2/3 seeds (documented two-copy floor);
overhead 1.994–1.995× at 30/60/120 s durations. Measure on an idle machine —
the Python harness is timing-sensitive under CPU load.
