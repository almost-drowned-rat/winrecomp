/*
 * wr_net loopback test: a host and three guests in one process on 127.0.0.1, with simulated loss and lag
 * (WR_NET_SIM_LOSS / WR_NET_SIM_LAG set by the test). Checks: join, peer lists, reliable order under loss
 * (also a 20 KB message in parts), relay guest -> guest, join codes, a guest timing out is reported as LEFT
 * and the others go on.
 */
#include "platform/wr_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static void nap(void) { Sleep(1); }
#else
#include <time.h>
static void nap(void) { struct timespec t = { 0, 1000000 }; nanosleep(&t, NULL); }
#endif

#include <stdarg.h>
#include <stdint.h>
#ifdef _WIN32
uint32_t wr_time_ms(void) { return GetTickCount(); }
#else
uint32_t wr_time_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
#endif
void wr_log(const char *fmt, ...) { va_list a; va_start(a, fmt); vprintf(fmt, a); va_end(a); printf("\n"); }

#define N 4
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

typedef struct { int connected, joined[17], left[17], next_seq[17], got_big, failed; } st;
static st S[N];
static wr_net *net[N];

static void pump(int ms)
{
    uint32_t end = wr_time_ms() + (uint32_t)ms;
    while ((int32_t)(wr_time_ms() - end) < 0) {
        for (int i = 0; i < N; i++) {
            if (!net[i])
                continue;
            wr_net_event e;
            while (wr_net_poll(net[i], &e)) {
                switch (e.kind) {
                case WR_NET_EV_CONNECTED: S[i].connected = 1; break;
                case WR_NET_EV_FAILED: S[i].failed = 1; break;
                case WR_NET_EV_JOINED: S[i].joined[e.peer] = 1; break;
                case WR_NET_EV_LEFT: S[i].left[e.peer] = 1; break;
                case WR_NET_EV_DATA:
                    if (e.len == 20000) {
                        int ok = 1;
                        for (int k = 0; k < e.len; k++)
                            ok &= e.data[k] == (uint8_t)(k * 7);
                        CHECK(ok, "big message damaged at %d", i);
                        S[i].got_big++;
                    } else if (e.len == 4) {
                        int seq = e.data[0] | e.data[1] << 8;
                        CHECK(seq == S[i].next_seq[e.peer], "node %d from %d: seq %d, want %d", i, e.peer, seq,
                              S[i].next_seq[e.peer]);
                        S[i].next_seq[e.peer] = seq + 1;
                    }
                    break;
                default: break;
                }
            }
        }
        nap();
    }
}

int main(void)
{
    char code[32], back[64];
    CHECK(wr_net_code_make("192.168.1.20:27820", code, sizeof code), "code_make");
    CHECK(strlen(code) == 14 && code[4] == '-' && code[9] == '-', "code as XXXX-XXXX-XXXX: %s", code);
    CHECK(!wr_net_code_parse("1111-1111-2222", back, sizeof back), "a made-up code must fail");
    CHECK(wr_net_code_parse(code, back, sizeof back) && !strcmp(back, "192.168.1.20:27820"), "code round trip %s", back);
    code[3] = code[3] == 'A' ? 'B' : 'A';
    CHECK(!wr_net_code_parse(code, back, sizeof back), "a wrong letter must fail");
    printf("code ok\n");
    uint8_t sym[WR_NET_SYM_PLACES];
    const char *sa[] = { "203.0.113.7:27827", "255.255.255.255:27820", "0.0.0.0:27820", "10.1.2.3:27823" };
    for (int i = 0; i < 4; i++) {
        CHECK(wr_net_sym_make(sa[i], sym), "sym_make %s", sa[i]);
        CHECK(wr_net_sym_parse(sym, back, sizeof back) && !strcmp(back, sa[i]), "sym round trip %s", back);
    }
    CHECK(!wr_net_sym_make("203.0.113.7:40000", sym), "a port outside the range has no symbol code");
    int caught = 0, tries = 0;
    wr_net_sym_make("192.168.1.20:27820", sym);
    for (int p = 0; p < WR_NET_SYM_PLACES; p++)   /* every single wrong symbol: most must fail */
        for (int s = 0; s < WR_NET_SYM_COUNT; s++) {
            uint8_t t[WR_NET_SYM_PLACES];
            memcpy(t, sym, sizeof t);
            if (t[p] == s)
                continue;
            t[p] = (uint8_t)s;
            tries++;
            caught += !wr_net_sym_parse(t, back, sizeof back);
        }
    CHECK(caught * 10 >= tries * 8, "wrong symbols caught %d of %d", caught, tries);
    printf("symbols ok (%d of %d single mistakes caught)\n", caught, tries);

#ifdef _WIN32
    _putenv("WR_NET_SIM_LOSS=15");
    _putenv("WR_NET_SIM_LAG=40");
#else
    setenv("WR_NET_SIM_LOSS", "15", 1);
    setenv("WR_NET_SIM_LAG", "40", 1);
#endif
    srand(1);
    net[0] = wr_net_host(0, "host", 77, 12, "settings", 9);
    CHECK(net[0] != NULL, "host");
    char where[32];
    snprintf(where, sizeof where, "127.0.0.1:%u", wr_net_port(net[0]));
    for (int i = 1; i < N; i++) {
        net[i] = wr_net_join(where, i == 1 ? "a" : i == 2 ? "b" : "c", 77);
        pump(150);
    }
    pump(3000);
    for (int i = 1; i < N; i++) {
        CHECK(S[i].connected, "guest %d not connected", i);
        for (int j = 1; j <= N; j++)
            if (j != wr_net_self(net[i]))
                CHECK(S[i].joined[j], "guest %d does not know %d", i, j);
    }
    CHECK(wr_net_count(net[0]) == N, "count %d", wr_net_count(net[0]));
    {   /* a wrong version is refused */
        wr_net *bad = wr_net_join(where, "old", 76);
        int failed = 0;
        for (int k = 0; k < 3000 && !failed; k++) {
            wr_net_event e;
            while (wr_net_poll(bad, &e))
                failed |= e.kind == WR_NET_EV_FAILED && e.reason == WR_NET_FAIL_VERSION;
            pump(1);
        }
        CHECK(failed, "version refusal");
        wr_net_close(bad);
    }
    printf("join ok\n");

    /* 300 reliable messages from everyone to everyone, plus one big one each */
    static uint8_t big[20000];
    for (int k = 0; k < (int)sizeof big; k++)
        big[k] = (uint8_t)(k * 7);
    for (int m = 0; m < 300; m++) {
        for (int i = 0; i < N; i++) {
            uint8_t b[4] = { (uint8_t)m, (uint8_t)(m >> 8), 0, 0 };
            wr_net_send(net[i], 0, b, 4, 1);
        }
        if (m == 150)
            for (int i = 0; i < N; i++)
                wr_net_send(net[i], 0, big, sizeof big, 1);
        pump(5);
    }
    pump(4000);
    for (int i = 0; i < N; i++)
        for (int j = 1; j <= N; j++)
            if (j != wr_net_self(net[i]))
                CHECK(S[i].next_seq[j] == 300, "node %d got %d of 300 from %d", i, S[i].next_seq[j], j);
    for (int i = 0; i < N; i++)
        CHECK(S[i].got_big == N - 1, "node %d got %d big", i, S[i].got_big);
    printf("reliable ok (rtt host->2 %d ms)\n", wr_net_peer_rtt(net[0], 2));

    /* guest 3 vanishes without a word: everyone else hears LEFT within the timeout, and goes on */
    int gone = wr_net_self(net[3]);
    wr_net *dead = net[3];
    net[3] = NULL;
    pump(WR_NET_TIMEOUT_MS + 1500);
    for (int i = 0; i < 3; i++)
        CHECK(S[i].left[gone], "node %d did not see %d leave", i, gone);
    CHECK(wr_net_count(net[0]) == 3, "count after leave %d", wr_net_count(net[0]));
    wr_net_close(dead);
    /* a clean BYE */
    wr_net_close(net[2]);
    net[2] = NULL;
    pump(1500);
    CHECK(S[0].left[3] || S[0].left[2], "bye seen");
    printf("leave ok\n");

    wr_net_close(net[1]);
    wr_net_close(net[0]);
    printf(fails ? "test_net: %d FAILED\n" : "test_net: all passed\n", fails);
    return fails != 0;
}
