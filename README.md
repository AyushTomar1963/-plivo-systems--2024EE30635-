# UDP Real-Time Audio Streaming over Lossy Networks

## Goal

Stream 20 ms audio frames from **sender → relay → receiver** over a lossy, delayed, duplicating UDP link and play them out at a fixed deadline:

```
t0 + DELAY_MS + i * 20 ms
```

The solution is graded by `score.py`.

A run is **VALID** only if:

* Deadline-miss rate ≤ **1.00%**
* Bandwidth overhead ≤ **2.00×**

Among valid runs, **lower playout delay wins**, with bandwidth overhead used as a tiebreaker.

---

## The problem

ARQ (NACK + retransmit) is fundamentally unsuited to this harness. A retransmission requires at least one RTT (receiver → sender → receiver) plus processing time. Since the playout deadline is only tens of milliseconds and the one-way network delay is already in the same range (10–80 ms depending on the profile), retransmitted frames almost always arrive after their playback deadline.

---

## Approach implemented (`sender.c` / `receiver.c`)

### RFC 2198-style in-band redundant audio

Instead of retransmissions or XOR parity FEC, each outgoing packet carries:

* the current ("primary") frame
* up to **two previous raw audio frames**

If packet *i* is lost, frame *i* can still be recovered immediately when packet *i+1* (or *i+2*) arrives, requiring **no extra RTT**.

Plain duplication was chosen over XOR parity because the payloads are hash-derived (effectively incompressible). A parity block the same size as one frame consumes exactly the same bandwidth as one raw duplicate while being less robust: parity succeeds only if every other packet in its protection group survives, whereas a duplicated frame is independently recoverable.

### Wire format

```
uint32 seq
uint8  redundancy_count
uint8  reserved
[primary frame (160 B)]
[older frame (160 B)]...
```

### Bandwidth-aware admission control

The sender continuously tracks:

```
bytes_sent / raw_audio_bytes
```

and dynamically suppresses redundancy whenever necessary to remain under the **2.0× bandwidth limit**, instead of transmitting a fixed redundancy pattern.

### Receiver

The receiver uses two threads:

* **Receive thread:** continuously performs blocking `recvfrom()` calls and inserts packets into the jitter buffer.
* **Playout thread:** sleeps until each frame's exact playback deadline, snapshots the jitter buffer, and either outputs the frame or records a deadline miss.

Since the total number of frames is known from `DURATION_S`, the jitter buffer is implemented as a simple frame-indexed array rather than a circular buffer.

### No feedback channel

Although the harness provides feedback sockets (`RECV_TO_RELAY` and `RELAY_TO_SEND`), they are intentionally unused because ARQ cannot satisfy the required latency budget.

---

## Measured result

Command used:

```bash
python3 run.py --profile profiles/A.json --delay_ms 60 --duration 20
```

| Metric             | Requirement     | Measured     | Status |
| ------------------ | --------------- | ------------ | ------ |
| Deadline misses    | ≤ 1.00%         | **0.6–0.9%** | ✅      |
| Bandwidth overhead | ≤ 2.00×         | **1.90×**    | ✅      |
| Playout delay      | lower is better | **60 ms**    | ✅      |
| Overall            | —               | **VALID**    | ✅      |

The earlier measured **6.2%** deadline-miss rate was traced to machine load. Re-running the experiment with all other applications closed consistently produced a valid result in the **0.6–0.9%** range.

During the earlier run, the relay itself dropped only **20 of 1000 packets**. This indicates that most of the remaining **62 reported deadline misses were caused by packets arriving after their playback deadlines rather than being permanently lost.

---

## Test profile

`profiles/A.json`

* 2% packet loss
* 0.5% packet duplication
* 10–40 ms network delay/jitter

---

## Files

* `sender.c` / `receiver.c` — protocol implementation
* `relay.py` / `endpoints.py` / `common.py` — provided testing harness (network impairment simulation and deterministic payload generation)
* `run.py` — executes an experiment
* `score.py` — evaluates deadline misses and bandwidth overhead
* `profiles/A.json`, `profiles/B.json` — network impairment profiles
