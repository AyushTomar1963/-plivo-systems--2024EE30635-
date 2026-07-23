# Flaky Network — Low-Latency UDP Media Transport

**Goal:** stream 20ms audio frames sender→relay→receiver over a lossy,
delayed, duplicating UDP link and play them out at a fixed deadline
(`t0 + DELAY_MS + i*20ms`). Scored by `score.py`:

- **VALID** run requires deadline-miss rate ≤ 1.00% **and** bandwidth
  overhead ≤ 2.00x.
- Among valid runs, **lower playout delay wins**; overhead breaks ties.

## The problem

ARQ (NACK + retransmit) is fundamentally unsuited to this harness: a NACK
needs ≥1 RTT to cross sender↔receiver plus processing time. With a playout
delay target in the tens of ms and one-way delay already comparable to
that (test profiles: 10-80ms), a retransmitted frame almost always lands
*after* its deadline.

## Approach actually implemented (`sender.c` / `receiver.c`)

- **RFC 2198-style in-band redundant-audio piggybacking** — *not* XOR
  parity FEC. Each outgoing packet carries the current ("primary") frame
  plus the raw bytes of 0-2 older frames. If packet *i* is lost, frame *i*
  can still be recovered the instant packet *i+1* (or *i+2*) arrives —
  zero extra RTTs, since recovery only needs the *next* packet, not a
  round trip. Plain duplication was deliberately chosen over XOR/parity:
  the payload here is hash-derived (incompressible), so a same-sized
  parity block covering N frames costs exactly as much as one more raw
  duplicate while being strictly *less* robust (parity only recovers if
  every other member of its group survived; a raw duplicate stands alone).
- **Wire format**: `uint32 seq | uint8 redundancy_count | uint8 reserved |
  [primary 160B][older frame 160B]...`
- **Bandwidth-aware admission control** — sender tracks cumulative bytes
  sent vs. cumulative raw bytes and dynamically drops redundancy on some
  packets to stay under the 2.0x cap instead of using a fixed pattern.
- **Receiver**: two threads — a blocking `recvfrom()` loop that never
  stalls playout timing, and a playout loop that sleeps until each frame's
  exact deadline, snapshots the jitter buffer, and emits a miss if the
  slot is still empty. Flat frame-indexed buffer (not a ring) since total
  frame count is known upfront from `DURATION_S`.
- No feedback path is used (`RECV_TO_RELAY`/`RELAY_TO_SEND` sit idle) —
  by design, since ARQ doesn't help at this delay budget (see above).

## Measured result (this report)

```
python3 run.py --profile profiles/A.json --delay_ms 60 --duration 20
```

| Metric | Cap | Measured | Pass? |
|---|---|---|---|
| Deadline misses | ≤ 1.00% | **6.20%** (62/1000 frames) | ❌ |
| Bandwidth overhead | ≤ 2.00x | **1.90x** | ✅ |
| Playout delay | lower is better (only counts if valid) | 60ms | — |
| **Overall** | | | **INVALID** |

`profiles/A.json` is the *mild* profile (2% loss, 0.5% dup, 10-40ms delay
jitter) — a 6.2% miss rate here means the redundancy depth/placement isn't
yet tuned to actually cover the loss+dup pattern this profile produces at
`delay_ms=60`, even though the design on paper (RFC 2198 piggyback) should
comfortably beat 1% at this loss rate. Likely next debugging step: log how
many of the 62 misses are "arrived late" vs. "never arrived at all" — the
former means the playout deadline (60ms) is too tight for how the
redundancy is scheduled, the latter means a redundancy/scheduling bug.
`profiles/B.json` (moderate: 5% loss, 1% dup, 20-80ms) has not been run yet.

## Files

- `sender.c` / `receiver.c` — the actual protocol implementation (built via
  `make`; binaries already present as `sender` / `receiver`).
- `relay.py` / `endpoints.py` / `common.py` — harness (impairment
  simulation + deterministic payload generation), not student code.
- `run.py` — orchestrates one experiment; `score.py` grades it.
- `profiles/A.json`, `profiles/B.json` — network impairment profiles.
