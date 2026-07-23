/* SENDER — RFC 2198-style in-band redundant-audio piggybacking.
 *
 * ============================ DESIGN RATIONALE ============================
 * ARQ (NACK/retransmit) is fundamentally unsuited to this harness: a NACK
 * needs >= 1 RTT to cross sender<->receiver, plus processing time. With a
 * playout delay target in the tens of ms and one-way network delay already
 * comparable to that (profiles here: 10-80ms), a retransmitted frame almost
 * always lands *after* its playout deadline t0 + DELAY_MS + i*20ms. So this
 * sender does NOT implement ARQ and never listens for feedback.
 *
 * Instead, per RFC 2198 ("RTP Payload for Redundant Audio Data"), each
 * outgoing packet piggybacks the raw bytes of one or more *older* frames
 * alongside the current ("primary") frame. If packet i is lost, frame i can
 * still be recovered the instant packet i+1 arrives — zero extra RTTs,
 * because recovery only requires waiting for the *next* packet in the
 * stream, not a round trip back to the sender. RFC 5109-style XOR/parity FEC
 * across a group buys nothing extra here: our payload is effectively random
 * (hash-derived test data, incompressible), so a same-sized XOR parity block
 * covering N frames is exactly as big as one more raw duplicate frame while
 * being strictly less useful (parity recovers only if *every other* member
 * of the group survived; a raw duplicate stands on its own). So plain
 * piggyback duplication is the right tool for K=1..2 redundancy depth here.
 *
 * ============================== WIRE FORMAT ================================
 *   offset 0: uint32_t seq             (big-endian) - seq of PRIMARY frame
 *   offset 4: uint8_t  redundancy_count - number of older frames appended
 *   offset 5: uint8_t  reserved         - always 0, for future flags
 *   offset 6: [primary frame, 160B] [frame seq-1, 160B] [frame seq-2, 160B]...
 * Total size = 6 + (redundancy_count + 1) * 160 bytes.
 *
 * ======================= BANDWIDTH-AWARE SCHEDULING ========================
 * The 2.0x overhead cap is a HARD constraint (RFC 2198 redundancy is a
 * strict superset of the primary stream, i.e. it can never reduce loss
 * resilience below "send once" — but it can definitely bust the byte
 * budget if applied blindly: primary(160) + one full redundant frame(160)
 * already equals 320B = 2.0x with ZERO bytes left for a header). Sending a
 * full extra frame on literally every packet is therefore infeasible.
 *
 * Instead of a fixed redundancy pattern, the sender runs a simple
 * self-clocked admission-control loop: track cumulative bytes actually sent
 * so far (sent_bytes_total) vs. cumulative raw bytes represented so far
 * (raw_bytes_total = frames_seen * 160), and only include as much
 * redundancy on THIS packet as keeps sent_bytes_total under
 * TARGET_RATIO * raw_bytes_total (TARGET_RATIO < 2.0, a safety margin below
 * the hard cap). This adapts automatically: it front-loads extra redundancy
 * while budget is slack (stream start) and settles into a sustainable
 * steady-state pattern (mostly K=1, periodically dropping to K=0 to stay
 * under budget) without needing to know the loss profile in advance.
 *
 * Ports (127.0.0.1): bind 47010 (frames from harness source), send 47001
 * (media to relay). Feedback (47004) is intentionally unused (no ARQ).
 *
 * Env vars available: T0, DURATION_S, DELAY_MS (unused by sender directly;
 * only the receiver needs them to compute playout deadlines).
 *
 * build: make        run: python3 run.py --delay_ms 60
 */
#include <arpa/inet.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define PAYLOAD_BYTES     160
#define HEADER_BYTES      6
#define MAX_REDUNDANCY    2      /* look back at most this many frames */
#define RING_SIZE         8      /* > MAX_REDUNDANCY, room for jitter/dup */
#define TARGET_RATIO      1.90   /* stay safely under the 2.00x hard cap */

typedef struct {
    int have;
    uint32_t seq;
    unsigned char data[PAYLOAD_BYTES];
} RingSlot;

int main(void) {
    int in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(47010);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47010");
        return 1;
    }

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in relay = {0};
    relay.sin_family = AF_INET;
    relay.sin_port = htons(47001);
    relay.sin_addr.s_addr = inet_addr("127.0.0.1");

    RingSlot ring[RING_SIZE];
    memset(ring, 0, sizeof ring);

    double raw_bytes_total = 0.0;   /* frames_seen * PAYLOAD_BYTES */
    double sent_bytes_total = 0.0;  /* actual bytes sent to the relay */

    unsigned char in_buf[2048];
    unsigned char pkt[HEADER_BYTES + (MAX_REDUNDANCY + 1) * PAYLOAD_BYTES];

    for (;;) {
        ssize_t n = recvfrom(in_fd, in_buf, sizeof in_buf, 0, NULL, NULL);
        if (n < (ssize_t)(4 + PAYLOAD_BYTES)) continue; /* malformed */

        uint32_t seq_be;
        memcpy(&seq_be, in_buf, 4);
        uint32_t seq = ntohl(seq_be);
        const unsigned char *frame = in_buf + 4;

        /* store this frame in the lookback ring for future piggybacking */
        RingSlot *cur = &ring[seq % RING_SIZE];
        cur->have = 1;
        cur->seq = seq;
        memcpy(cur->data, frame, PAYLOAD_BYTES);

        raw_bytes_total += PAYLOAD_BYTES;

        /* how many older frames are actually available to attach? */
        int max_avail = 0;
        for (int k = 1; k <= MAX_REDUNDANCY; k++) {
            if (seq < (uint32_t)k) break;
            uint32_t idx = seq - (uint32_t)k;
            RingSlot *s = &ring[idx % RING_SIZE];
            if (!s->have || s->seq != idx) break;
            max_avail = k;
        }

        /* pick the largest redundancy count that fits the running budget */
        int count = 0;
        for (int k = max_avail; k >= 0; k--) {
            double pkt_size = HEADER_BYTES + (double)(k + 1) * PAYLOAD_BYTES;
            if (sent_bytes_total + pkt_size <= TARGET_RATIO * raw_bytes_total) {
                count = k;
                break;
            }
        }

        /* build the wire packet: header + primary + redundant frames */
        size_t off = 0;
        uint32_t seq_out = htonl(seq);
        memcpy(pkt + off, &seq_out, 4); off += 4;
        pkt[off++] = (unsigned char)count;
        pkt[off++] = 0; /* reserved */
        memcpy(pkt + off, frame, PAYLOAD_BYTES); off += PAYLOAD_BYTES;
        for (int k = 1; k <= count; k++) {
            uint32_t idx = seq - (uint32_t)k;
            memcpy(pkt + off, ring[idx % RING_SIZE].data, PAYLOAD_BYTES);
            off += PAYLOAD_BYTES;
        }

        sendto(out_fd, pkt, off, 0, (struct sockaddr *)&relay, sizeof relay);
        sent_bytes_total += (double)off;
    }
    return 0;
}
