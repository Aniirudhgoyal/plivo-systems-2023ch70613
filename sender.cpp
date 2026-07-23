/* SENDER — adaptive time-diversity redundancy under a hard 2.0x byte cap.
 *
 * Ports (all 127.0.0.1):
 *   bind 47010  <- harness source, frame i at t0 + i*20ms (u32 BE seq + 160B)
 *   send 47001  -> relay uplink (our wire format)
 *   bind 47004  <- receiver feedback, via the relay
 *
 * Every frame is sent the instant the source hands it over. Each frame also
 * gets exactly one extra copy, placed where it is most likely to survive:
 *
 *   K >= 1 : a copy of frame i-K rides K frames behind its original -> the
 *            two copies get independent drop/delay draws at the relay and
 *            time-diversity against loss bursts. Normally it piggybacks on
 *            frame i's carrier (u16 seq | u8 back=K | frame i | frame i-K,
 *            323B, header shared). When the receiver has latched its BURSTY
 *            flag the repeat goes as its own packet instead: two packets
 *            per 20ms slot advance the relay's per-packet burst state twice
 *            as fast, so the same K frames of lag put 2K draws between the
 *            copies.
 *   K == 0 : a standalone duplicate right away (163B). Chosen when the
 *            deadline leaves no room for a 20ms-later copy; drops are
 *            still drawn per packet, so a duplicate alone takes miss
 *            probability from p to ~p^2.
 *
 * K adapts: the receiver reports the p99 one-way delay it measures, and
 *   K = clamp( floor((DELAY_MS - p99 - margin) / 20ms), 0, 4 )
 * with margin = 12ms normally (repeat must still beat the deadline with p99
 * confidence) but 0 when BURSTY: inside a burst an insufficiently spaced
 * copy is near-certainly dead while an occasionally-late one still usually
 * arrives, so all headroom goes into lag.
 *
 * Budget: the relay bills every byte it receives in BOTH directions against
 * 2.0x of the 160B/frame raw stream. We pace to BUDGET_RATIO (1.995x):
 * media bytes are counted here; feedback bytes arrive exactly via the
 * receiver's own running total (worst-case estimate before its first
 * report). When the pacer says no, that frame's extra copy is sacrificed —
 * deliberately concentrated on isolated frames (see pick_needy) rather
 * than smeared as extra lag across every later frame.
 */
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <utility>
#include <vector>

namespace {

constexpr int PAYLOAD = 160;
constexpr int HARNESS_PKT = 4 + PAYLOAD;
constexpr int HDR = 3;                        // u16 seq (low bits) + u8 back
constexpr int PKT_SINGLE = HDR + PAYLOAD;     // 163
constexpr int PKT_DOUBLE = HDR + 2 * PAYLOAD; // 323
constexpr double FRAME_S = 0.020;
constexpr double BUDGET_RATIO = 1.995;        // hard cap is 2.00; the gap
// funds the tail flush (~5 packets) plus one in-flight feedback report
constexpr int K_MAX = 4;
constexpr double K_MARGIN_MS = 12.0;          // proc + scheduling slack
constexpr double FB_BYTES_PER_S = 48.0;       // receiver sends 12B / 250ms

double now_s() {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts.tv_sec + 1e-9 * ts.tv_nsec;
}

double env_num(const char *name, double fallback) {
    const char *v = getenv(name);
    return (v && *v) ? atof(v) : fallback;
}

uint32_t load_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
uint16_t load_be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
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
    double delay_ms = env_num("DELAY_MS", 60.0);
    long n_frames = (long)(duration * 1000.0 / 20.0 + 1e-6);
    n_frames = std::max(1L, std::min(n_frames, 1000000L));

    int frame_in = udp_bind(47010);
    int fb_in = udp_bind(47004);
    int out = socket(AF_INET, SOCK_DGRAM, 0);
    if (out < 0) { perror("socket out"); return 1; }
    sockaddr_in relay = dest(47001);

    std::vector<uint8_t> store((size_t)n_frames * PAYLOAD);
    std::vector<uint8_t> have(n_frames, 0);
    std::vector<uint8_t> copies(n_frames, 0);

    long frames_seen = 0, highest = -1;
    unsigned long long up_bytes = 0;
    uint32_t fb_down_bytes = 0; // receiver-reported, exact at the relay
    int K = 0;                  // start jitter-safe; feedback raises it
    bool bursty_mode = false;   // repeats go standalone: 2 pkts/frame makes
                                // the relay burn its burst state twice as fast
    bool fb_seen_once = false;
    uint16_t last_fbseq = 0;

    std::vector<std::pair<double, long>> tail; // (send_time, frame) after EOS
    size_t tail_idx = 0;
    bool tail_built = false;

    // everything through the relay, both directions, must stay under
    // 2.0 * 160 * frames; pace against BUDGET_RATIO minus feedback spend
    auto budget_ok = [&](double now, int extra) {
        double fb_est = std::max((double)fb_down_bytes,
                                 FB_BYTES_PER_S * std::max(0.0, now - t0) + 24.0);
        return (double)up_bytes + extra + fb_est
               <= BUDGET_RATIO * PAYLOAD * (double)frames_seen;
    };

    // repeat target for slot i: lag K is the geometry K was chosen for, so
    // serve it first; lag K+1 only as backstop (e.g. right after K changed).
    // Never older: serving a backlog first would shift every later repeat
    // to lag K+1 permanently (1 slot of capacity vs 1 new frame per slot),
    // silently degrading all backups instead of sacrificing one.
    auto pick_needy = [&](long i) -> long {
        for (int lag : {K, K + 1}) {
            long j = i - lag;
            if (j >= 0 && j < i && have[j] && copies[j] < 2) return j;
        }
        return -1;
    };

    // lag = frames since j was fresh; receiver adds it back to compute the
    // true launch time, keeping delay telemetry honest for old repeats
    auto send_single = [&](long j, long lag) {
        uint8_t pkt[PKT_SINGLE];
        store_be16(pkt, (uint16_t)j);
        pkt[2] = (uint8_t)std::min(lag, 250L);
        memcpy(pkt + HDR, &store[(size_t)j * PAYLOAD], PAYLOAD);
        sendto(out, pkt, PKT_SINGLE, 0, (sockaddr *)&relay, sizeof relay);
        up_bytes += PKT_SINGLE;
        copies[j]++;
    };

    for (;;) {
        double now = now_s();
        int timeout_ms = 50;
        if (tail_idx < tail.size()) {
            double dt = tail[tail_idx].first - now;
            timeout_ms = std::max(0, std::min(50, (int)(dt * 1000.0) + 1));
        }
        pollfd pfds[2] = {{frame_in, POLLIN, 0}, {fb_in, POLLIN, 0}};
        poll(pfds, 2, timeout_ms);

        if (pfds[0].revents & POLLIN) {
            uint8_t buf[2048];
            for (;;) {
                ssize_t r = recvfrom(frame_in, buf, sizeof buf, 0, nullptr, nullptr);
                if (r < 0) break;
                if (r != HARNESS_PKT) continue;
                long i = (long)load_be32(buf);
                if (i < 0 || i >= n_frames || have[i]) continue;
                memcpy(&store[(size_t)i * PAYLOAD], buf + 4, PAYLOAD);
                have[i] = 1;
                frames_seen++;
                highest = std::max(highest, i);
                now = now_s();

                uint8_t pkt[PKT_DOUBLE];
                store_be16(pkt, (uint16_t)i);
                pkt[2] = 0;
                memcpy(pkt + HDR, &store[(size_t)i * PAYLOAD], PAYLOAD);
                int len = PKT_SINGLE;
                if (K >= 1 && !bursty_mode) {
                    long j = pick_needy(i);
                    if (j >= 0 && budget_ok(now, PKT_DOUBLE)) {
                        pkt[2] = (uint8_t)(i - j);
                        memcpy(pkt + HDR + PAYLOAD, &store[(size_t)j * PAYLOAD], PAYLOAD);
                        len = PKT_DOUBLE;
                        copies[j]++;
                    }
                }
                sendto(out, pkt, len, 0, (sockaddr *)&relay, sizeof relay);
                up_bytes += len;
                copies[i]++;
                if (K == 0) {
                    if (budget_ok(now, PKT_SINGLE))
                        send_single(i, 0); // immediate duplicate, independent draws
                } else if (bursty_mode) {
                    // lagged repeat as its own packet: same deadline geometry,
                    // but two packets per frame put 2K burst-state draws
                    // between a frame's two copies instead of K
                    long j = pick_needy(i);
                    if (j >= 0 && budget_ok(now, PKT_SINGLE))
                        send_single(j, i - j);
                }

                if (i == n_frames - 1 && !tail_built) {
                    // last frames have no future carriers; schedule their
                    // second copies at the cadence a carrier would have had
                    tail_built = true;
                    int kt = std::max(K, 1);
                    for (long j = std::max(0L, n_frames - kt - 2); j < n_frames; j++)
                        if (have[j] && copies[j] < 2)
                            tail.push_back({t0 + (j + kt) * FRAME_S, j});
                    std::sort(tail.begin(), tail.end());
                }
            }
        }

        if (pfds[1].revents & POLLIN) {
            uint8_t fb[64];
            for (;;) {
                ssize_t r = recvfrom(fb_in, fb, sizeof fb, 0, nullptr, nullptr);
                if (r < 0) break;
                if (r != 12 || fb[0] != 0xFB) continue;
                uint16_t fseq = load_be16(fb + 2);
                if (fb_seen_once && (int16_t)(fseq - last_fbseq) <= 0)
                    continue; // stale or duplicated report
                fb_seen_once = true;
                last_fbseq = fseq;
                fb_down_bytes = std::max(fb_down_bytes, load_be32(fb + 8));
                bool bursty = fb[1] & 2;
                if (fb[1] & 1) {
                    int p99 = load_be16(fb + 4);
                    // bursts kill adjacent packets: spacing matters more than
                    // p99-safe lateness, so spend the whole margin on lag
                    double margin = bursty ? 0.0 : K_MARGIN_MS;
                    int k_new = (int)std::floor((delay_ms - p99 - margin) / 20.0);
                    k_new = std::max(0, std::min(K_MAX, k_new));
                    if (k_new == 0 && bursty && delay_ms - p99 >= 10.0)
                        k_new = 1; // sometimes-late lag beats always-dead dup
                    if (k_new != K || bursty != bursty_mode) {
                        fprintf(stderr, "[send] t=%5.1fs K %d->%d (p99=%dms%s)\n",
                                now_s() - t0, K, k_new, p99, bursty ? " bursty" : "");
                        K = k_new;
                        bursty_mode = bursty;
                    }
                }
            }
        }

        now = now_s();
        while (tail_idx < tail.size() && tail[tail_idx].first <= now) {
            long j = tail[tail_idx++].second;
            if (copies[j] < 2 && budget_ok(now, PKT_SINGLE))
                send_single(j, lround((now - t0) / FRAME_S) - j);
        }
    }
}
