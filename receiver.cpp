/* RECEIVER — forward-at-once + delay/loss telemetry feedback.
 *
 * Ports (all 127.0.0.1):
 *   bind 47002  <- media from our sender, via the hostile relay
 *   send 47020  -> harness player (4-byte big-endian seq + 160B payload)
 *   send 47003  -> feedback to our sender, via the relay
 *
 * The harness player records only the FIRST arrival of each seq and judges
 * it against the deadline, so the best "jitter buffer" is no buffer at all:
 * forward every not-yet-seen frame the microsecond it arrives. A late
 * forward can never displace an earlier one, so forwarding is always safe.
 *
 * Media wire format (ours): u16 BE seq | u8 back | frame(seq)
 *                           [| frame(seq-back) when len==323]
 * seq is the low 16 bits of the frame number; we unwrap it against the
 * highest frame seen (in-flight window is tiny compared to 65536), so any
 * run duration works while every media packet saves 2 header bytes —
 * bytes that the 2.0x cap converts directly into extra redundancy copies.
 *
 * Feedback (12B, every 250ms): 0xFB | flags | u16 fbseq | u16 p99_delay_ms
 *   | u16 loss_permille | u32 fb_bytes_total
 *   flags bit0 = p99 valid, bit1 = burst losses observed.
 * p99 one-way delay is measured against each packet's true launch time
 * T0 + (seq+back)*20ms (same host, same clock) — lagged repeats carry
 * their launch offset in `back` so old-frame copies don't pollute the
 * jitter estimate. The sender uses p99 to place redundancy, and
 * fb_bytes_total lets it account feedback against the 2.0x cap exactly.
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace {

constexpr int PAYLOAD = 160;
constexpr int HDR = 3;                    // u16 seq (low bits) + u8 back
constexpr int PKT_SINGLE = HDR + PAYLOAD; // 163
constexpr int PKT_DOUBLE = HDR + 2 * PAYLOAD; // 323
constexpr int HARNESS_PKT = 4 + PAYLOAD;  // 164, format for the player
constexpr double FRAME_S = 0.020;
constexpr double FB_PERIOD_S = 0.25;
constexpr int FB_LEN = 12;
constexpr int DRING = 512;                // delay samples kept

double now_s() {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec + 1e-9 * ts.tv_nsec;
}

double env_num(const char *name, double fallback) {
    const char *v = getenv(name);
    return (v && *v) ? atof(v) : fallback;
}

uint16_t load_be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
void store_be32(uint8_t *p, uint32_t v) {
    p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v;
}
void store_be16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }

int udp_bind(int port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); exit(1); }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (bind(fd, (sockaddr *)&a, sizeof a) < 0) { perror("bind"); exit(1); }
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

sockaddr_in dest(int port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = inet_addr("127.0.0.1");
    return a;
}

} // namespace

int main() {
    double t0 = env_num("T0", now_s());
    double duration = env_num("DURATION_S", 30.0);
    long n_frames = (long)(duration * 1000.0 / 20.0 + 1e-6);
    n_frames = std::max(1L, std::min(n_frames, 1000000L));

    int media_in = udp_bind(47002);
    int out = socket(AF_INET, SOCK_DGRAM, 0);
    if (out < 0) { perror("socket out"); return 1; }
    sockaddr_in player = dest(47020);
    sockaddr_in fb_dst = dest(47003);

    std::vector<uint8_t> seen(n_frames, 0);         // delivered to player
    std::vector<uint8_t> carrier_seen(n_frames, 0); // seq arrived as a carrier
    long seen_cnt = 0, highest = -1;

    uint16_t dring[DRING];
    int dcnt = 0, dpos = 0;

    uint32_t fb_bytes = 0;
    uint16_t fbseq = 0;
    long ticks = 0;
    double next_fb = t0; // no data flows before t0, no point reporting earlier
    // sticky: once the sender reacts, its 2-packets-per-slot mode masks the
    // very gaps we detect bursts by, so a cleared flag would just flap
    bool bursty_latched = false;

    auto deliver = [&](long j, const uint8_t *payload) {
        if (j < 0 || j >= n_frames || seen[j]) return;
        seen[j] = 1;
        seen_cnt++;
        highest = std::max(highest, j);
        uint8_t pkt[HARNESS_PKT];
        store_be32(pkt, (uint32_t)j);
        memcpy(pkt + 4, payload, PAYLOAD);
        sendto(out, pkt, HARNESS_PKT, 0, (sockaddr *)&player, sizeof player);
    };

    for (;;) {
        double now = now_s();
        int timeout_ms = (int)((next_fb - now) * 1000.0) + 1;
        timeout_ms = std::max(0, std::min(timeout_ms, 50));

        pollfd pfd{media_in, POLLIN, 0};
        poll(&pfd, 1, timeout_ms);

        // low 16 bits -> full frame number, nearest to the highest seen
        auto unwrap = [&](uint16_t s16) -> long {
            long base = highest < 0 ? 0 : highest;
            long cand = (base & ~0xFFFFL) | s16;
            long best = cand;
            for (long alt : {cand - 65536L, cand + 65536L})
                if (labs(alt - base) < labs(best - base)) best = alt;
            return best;
        };

        if (pfd.revents & POLLIN) {
            uint8_t buf[2048];
            for (;;) {
                ssize_t r = recvfrom(media_in, buf, sizeof buf, 0, nullptr, nullptr);
                if (r < 0) break;
                if (r != PKT_SINGLE && r != PKT_DOUBLE) continue;
                long seq = unwrap(load_be16(buf));
                int back = buf[2];
                if (seq < 0 || seq >= n_frames) continue;
                deliver(seq, buf + HDR);
                // doubles launch at their carrier's slot; singles carry a
                // launch offset in `back` (0 = fresh primary / immediate dup)
                long launch = seq;
                if (r == PKT_DOUBLE) {
                    if (back >= 1) deliver(seq - back, buf + HDR + PAYLOAD);
                } else {
                    launch = seq + back;
                }
                if (launch < n_frames) carrier_seen[launch] = 1;
                // one-way delay of this packet against its true launch time
                double d_ms = (now_s() - (t0 + launch * FRAME_S)) * 1000.0;
                d_ms = std::max(0.0, std::min(d_ms, 65000.0));
                dring[dpos] = (uint16_t)d_ms;
                dpos = (dpos + 1) % DRING;
                dcnt = std::min(dcnt + 1, DRING);
            }
        }

        now = now_s();
        if (now >= next_fb) {
            next_fb += FB_PERIOD_S;
            if (next_fb < now) next_fb = now + FB_PERIOD_S;

            uint8_t flags = 0;
            uint16_t p99 = 0xFFFF;
            if (dcnt >= 32) {
                uint16_t tmp[DRING];
                memcpy(tmp, dring, dcnt * sizeof(uint16_t));
                std::sort(tmp, tmp + dcnt);
                p99 = tmp[(int)(0.99 * (dcnt - 1))];
                flags |= 1;
            }
            // burst detector: runs of >=3 consecutive carrier losses, well
            // behind the live edge so in-flight packets don't look lost
            long whi = highest - 8, wlo = std::max(0L, whi - 400);
            int triples = 0;
            for (long j = wlo; j + 2 <= whi; j++)
                if (!carrier_seen[j] && !carrier_seen[j + 1] && !carrier_seen[j + 2])
                    triples++;
            if (triples >= 1) bursty_latched = true;
            if (bursty_latched) flags |= 2;

            uint16_t loss_pm = 0;
            if (highest >= 0)
                loss_pm = (uint16_t)std::min(1000L,
                    1000L * (highest + 1 - seen_cnt) / (highest + 1));

            fb_bytes += FB_LEN; // relay counts this packet even if it drops it
            uint8_t fb[FB_LEN];
            fb[0] = 0xFB;
            fb[1] = flags;
            store_be16(fb + 2, fbseq++);
            store_be16(fb + 4, p99);
            store_be16(fb + 6, loss_pm);
            store_be32(fb + 8, fb_bytes);
            sendto(out, fb, FB_LEN, 0, (sockaddr *)&fb_dst, sizeof fb_dst);

            if (++ticks % 20 == 0)
                fprintf(stderr, "[recv] t=%5.1fs seen=%ld/%ld loss=%upm p99=%ums%s\n",
                        now - t0, seen_cnt, highest + 1, loss_pm,
                        p99 == 0xFFFF ? 0 : p99, (flags & 2) ? " BURSTY" : "");
        }
    }
}
