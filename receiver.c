/* RECEIVER — jitter buffer + de-jitter/reorder/de-dup + timed playout.
 *
 * ============================ DESIGN RATIONALE ============================
 * Counterpart to sender.c's RFC 2198-style piggyback redundancy. This
 * receiver never sends NACKs/feedback (see sender.c for why ARQ is a
 * latency trap at these delay budgets) — it is purely a passive combiner:
 * every arriving packet may carry a primary frame AND 0-2 redundant
 * (older) frames; each is immediately unpacked and dropped into a
 * frame-indexed buffer, so a redundant copy that "wins the race" against
 * its own primary being lost fills the gap with zero extra RTTs.
 *
 * Two threads:
 *   1. recv_thread(): blocking recvfrom() loop on the media socket (47002).
 *      Parses the wire header, unpacks every (primary + redundant) frame
 *      in the packet, and writes each into buf[frame_index] under a mutex
 *      -- but only if that slot is still empty, so duplicates (from the
 *      relay's dup impairment, or two independent copies of the same frame
 *      arriving via different packets' redundancy) are harmless no-ops.
 *      Because this thread only ever *blocks on the socket*, it never
 *      stalls the playout timing below.
 *   2. main()/playout loop: a precise timer that, for each frame index i in
 *      order, sleeps until the exact deadline t0 + DELAY_MS + i*20ms, then
 *      snapshots buf[i] and — if present — emits the harness-format 164B
 *      packet (4B big-endian seq + 160B payload) to the player (47020).
 *      Anything not yet arrived by that instant is unrecoverable (its
 *      deadline has passed) and counts as a miss; the loop still advances
 *      to i+1 without blocking further.
 *
 * Buffering strategy: rather than a modulo ring buffer (which needs
 * wraparound bookkeeping to disambiguate "old" vs. "new" occupants of the
 * same slot), we allocate one flat array slot per absolute frame index for
 * the whole run. DURATION_S is known up front from the harness env, so the
 * total frame count is bounded and this is cheap (~160B * frame_count) and
 * trivially free of ring-wraparound bugs while still doing exactly what a
 * ring/heap jitter buffer keyed by sequence number would: absorb
 * reordering, duplicate, and jitter, and let redundant copies pre-fill
 * slots before their deadline.
 *
 * Ports (127.0.0.1): bind 47002 (media from relay), send 47020 (to
 * harness player). Feedback (47003) is intentionally unused (no ARQ).
 *
 * Env vars: T0 (epoch seconds, float), DURATION_S, DELAY_MS (playout
 * delay target in ms — deadline for frame i is t0 + DELAY_MS + i*20ms).
 *
 * build: make        run: python3 run.py --delay_ms 60
 */
#include <arpa/inet.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PAYLOAD_BYTES   160
#define HEADER_BYTES    6
#define MAX_REDUNDANCY  2
#define FRAME_MS        20

typedef struct {
    int have;
    unsigned char data[PAYLOAD_BYTES];
} Slot;

static Slot *g_buf = NULL;
static size_t g_cap = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_in_fd;

static void *recv_thread(void *arg) {
    (void)arg;
    unsigned char buf[2048];
    for (;;) {
        ssize_t n = recvfrom(g_in_fd, buf, sizeof buf, 0, NULL, NULL);
        if (n < (ssize_t)(HEADER_BYTES + PAYLOAD_BYTES)) continue;

        uint32_t seq_be;
        memcpy(&seq_be, buf, 4);
        uint32_t seq = ntohl(seq_be);
        uint8_t count = buf[4];
        if (count > MAX_REDUNDANCY) count = MAX_REDUNDANCY; /* defensive */

        size_t need = HEADER_BYTES + (size_t)(count + 1) * PAYLOAD_BYTES;
        if ((size_t)n < need) continue; /* truncated/corrupt: drop packet */

        pthread_mutex_lock(&g_lock);
        for (int k = 0; k <= count; k++) {
            if (seq < (uint32_t)k) continue; /* no such frame exists */
            uint32_t idx = seq - (uint32_t)k;
            if (idx >= g_cap) continue; /* out of the run's known range */
            if (!g_buf[idx].have) {
                memcpy(g_buf[idx].data,
                       buf + HEADER_BYTES + (size_t)k * PAYLOAD_BYTES,
                       PAYLOAD_BYTES);
                g_buf[idx].have = 1;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void sleep_until(double target) {
    for (;;) {
        double d = target - now_s();
        if (d <= 0) return;
        struct timespec ts;
        ts.tv_sec = (time_t)d;
        ts.tv_nsec = (long)((d - (double)ts.tv_sec) * 1e9);
        nanosleep(&ts, NULL);
    }
}

int main(void) {
    const char *t0_env = getenv("T0");
    const char *dur_env = getenv("DURATION_S");
    const char *delay_env = getenv("DELAY_MS");
    double t0 = t0_env ? atof(t0_env) : now_s();
    double duration_s = dur_env ? atof(dur_env) : 30.0;
    double delay_ms = delay_env ? atof(delay_env) : 60.0;

    long total_ms = (long)(duration_s * 1000.0 + 0.5);
    long n_frames = total_ms / FRAME_MS; /* matches harness endpoints.py */
    if (n_frames < 0) n_frames = 0;

    g_cap = (size_t)n_frames + 32; /* small margin, cheap flat allocation */
    g_buf = calloc(g_cap, sizeof(Slot));
    if (!g_buf) {
        fprintf(stderr, "receiver: failed to allocate jitter buffer\n");
        return 1;
    }

    g_in_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in in_addr = {0};
    in_addr.sin_family = AF_INET;
    in_addr.sin_port = htons(47002);
    in_addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(g_in_fd, (struct sockaddr *)&in_addr, sizeof in_addr) < 0) {
        perror("bind 47002");
        return 1;
    }

    int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in player = {0};
    player.sin_family = AF_INET;
    player.sin_port = htons(47020);
    player.sin_addr.s_addr = inet_addr("127.0.0.1");

    pthread_t th;
    if (pthread_create(&th, NULL, recv_thread, NULL) != 0) {
        perror("pthread_create");
        return 1;
    }

    /* SEND_MARGIN_S: the harness judges frame i "on time" iff the packet
     * PHYSICALLY ARRIVES at the player's socket at or before
     * t0 + DELAY_MS + i*20ms. sleep_until() only guarantees now >= target;
     * by the time we've taken the mutex, memcpy'd the payload, and called
     * sendto() (plus loopback transit + the player's own recv latency),
     * we are unavoidably a bit *after* whatever instant we woke up at. If
     * we wake up exactly AT the deadline, every single delivery lands
     * after it -> guaranteed 100% miss regardless of network delay. So we
     * target waking/sending a small margin *before* the true deadline,
     * then busy-poll (fine-grained) right up to the true deadline so a
     * frame that arrives during that margin window is still caught and
     * sent immediately, rather than only checking once. */
    const double SEND_MARGIN_S = 0.008;   /* 8ms safety margin (covers OS
                                            * scheduling jitter under load,
                                            * not just our own processing) */
    const double POLL_INTERVAL_S = 0.00025; /* 250us poll granularity */

    unsigned char out[4 + PAYLOAD_BYTES];
    for (long i = 0; i < n_frames; i++) {
        double deadline = t0 + delay_ms / 1000.0 + (double)i * FRAME_MS / 1000.0;
        double send_by = deadline - SEND_MARGIN_S;
        sleep_until(send_by);

        int have = 0;
        for (;;) {
            pthread_mutex_lock(&g_lock);
            have = ((size_t)i < g_cap) ? g_buf[i].have : 0;
            if (have) memcpy(out + 4, g_buf[i].data, PAYLOAD_BYTES);
            pthread_mutex_unlock(&g_lock);
            if (have) break;
            if (now_s() >= deadline) break; /* out of time: genuine miss */
            struct timespec ts = {0, (long)(POLL_INTERVAL_S * 1e9)};
            nanosleep(&ts, NULL);
        }

        if (have) {
            uint32_t seq_be = htonl((uint32_t)i);
            memcpy(out, &seq_be, 4);
            sendto(out_fd, out, sizeof out, 0, (struct sockaddr *)&player,
                   sizeof player);
        }
        /* else: deadline passed with nothing buffered -> unavoidable miss */
    }

    /* Playout finished; harness kills this process shortly after. Idle
     * rather than exit, so a slightly-early last frame or straggler
     * doesn't matter and we don't race the harness's own teardown. */
    for (;;) sleep(3600);
    return 0;
}
