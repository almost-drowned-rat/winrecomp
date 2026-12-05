/*
 * winrecomp runtime - network play over UDP (GTA 2 M9.2, 2026-12-05). See wr_net.h.
 *
 * Datagram: u8 magic 'G', u8 magic '2', u8 protocol, u8 type, then the type's fields (little endian).
 *   HELLO    guest -> host   u32 build, u8 name[32], u8 ver[24] (2026-12-05; an older guest sends no ver)
 *   WELCOME  host -> guest   u8 your_id, u8 max, u16 slen, sdata, then per peer present: u8 id, u8 name[32]
 *   REFUSE   host -> guest   u8 reason, text
 *   PEER     host -> guests  u8 id, u8 on (1 joined / 0 left), u8 reason, u8 name[32]
 *   DATA     either          u8 from, u8 to, u8 flags (1 reliable, 2 first part, 4 last part), u16 seq, payload
 *   ACK      either          u16 seq
 *   PING / PONG              u32 time (the sender's clock, echoed)
 *   BYE      either          -
 *   SDATA    host -> guests  sent as a reliable DATA from 0 with flag 8 (the session data)
 *   ASK / TELL (LAN)         ASK: -; TELL: u32 build, u8 players, u8 max, u8 started, u8 pad, u8 name[32], u8 ver[24]
 * "build" is the game's network version (GTA 2: GTA2_MP_PROTO), raised only when the world can differ; the ver
 * texts only name the versions in the messages ("the host has v1.2.3, you have v1.2.1 - please update").
 *
 * Reliable: per link (host <-> one guest) a 16-bit sequence; each reliable datagram is acknowledged at once, resent
 * after RTO (from the measured round trip) until acknowledged; the receiver delivers in sequence order (out of order
 * ones wait in a window of 512). A message larger than one datagram goes in parts (first / last flags) and is put
 * together on delivery - the order makes that trivial.
 */
#include "wr_net.h"
#ifdef WR_NET_STANDALONE   /* the loopback test: no SDL, it brings its own two helpers */
uint32_t wr_time_ms(void);
void wr_log(const char *fmt, ...);
#else
#include "wr.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#define sock_close closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#define sock_close close
#endif

#define PROTO 1
enum { T_HELLO = 1, T_WELCOME, T_REFUSE, T_PEER, T_DATA, T_ACK, T_PING, T_PONG, T_BYE, T_ASK, T_TELL };
enum { F_REL = 1, F_FIRST = 2, F_LAST = 4, F_SDATA = 8 };
#define DGRAM 1200          /* the payload of one datagram stays below every path's MTU */
#define PART (DGRAM - 16)
#define WIN 512             /* reliable receive window */
#define PING_MS 500
#define HELLO_MS 400
#define JOIN_GIVEUP_MS 6000

typedef struct pkt {        /* a reliable datagram waiting for its ACK */
    struct pkt *next;
    uint16_t seq;
    uint32_t sent_ms, first_ms;
    int len;
    int sent;               /* 0: waits for room in the send window */
    uint8_t d[DGRAM + 16];
} pkt;

/* reliable datagrams on the way at once per link: below the receiver's window (WIN), so nothing is sent that it
 * must throw away; more waits in the queue (a big burst came through only by slow resends: Linux test 12-05) */
#define SEND_WIN 256

typedef struct {
    int on;
    char name[WR_NET_NAME];
    struct sockaddr_in addr;   /* the host: each guest's; a guest: only [1] (the host) is used */
    uint32_t last_rx_ms, last_ping_ms;
    int rtt;                   /* smoothed, ms; -1 none yet */
    uint16_t tx_seq, rx_next;
    pkt *unacked;              /* in order; the ones not sent yet (sent 0) are at the end */
    int inflight;              /* sent, not acknowledged */
    /* receive window: datagrams ahead of rx_next */
    uint8_t *win[WIN];
    int win_len[WIN];
    /* a message being put together from parts */
    uint8_t *asm_buf;
    int asm_len;
} peer;

typedef struct ev_node {
    struct ev_node *next;
    wr_net_event ev;
    uint8_t *buf;
} ev_node;

typedef struct delayed {   /* WR_NET_SIM_LAG */
    struct delayed *next;
    uint32_t at_ms;
    struct sockaddr_in to;
    int len;
    uint8_t d[DGRAM + 64];
} delayed;

struct wr_net {
    sock_t s;
    int host, self, max, started, joining;
    uint32_t build, join_t0, hello_ms;
    uint16_t port;
    char name[WR_NET_NAME];
    peer p[WR_NET_MAX_PEERS + 1];   /* by id; a guest: [1] = the host */
    uint8_t sdata[WR_NET_SDATA];
    int slen;
    ev_node *evq, *evq_tail;
    uint8_t *ev_hold;   /* the data of the event handed out last */
    int sim_loss, sim_lag;
    delayed *dq;
};

/* ---- sockets ----------------------------------------------------------------------------------------------- */

static int net_init(void)
{
#ifdef _WIN32
    static int done;
    if (!done) {
        WSADATA w;
        if (WSAStartup(MAKEWORD(2, 2), &w) != 0)
            return 0;
        done = 1;
    }
#endif
    return 1;
}

static sock_t sock_open(uint16_t port, int broadcast)
{
    if (!net_init())
        return SOCK_BAD;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == SOCK_BAD)
        return SOCK_BAD;
    int one = 1;
    if (broadcast)
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    /* a datagram to a closed port must not make the next recvfrom fail (Windows reports ICMP "port unreachable") */
    BOOL no = FALSE;
    DWORD got = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &no, sizeof no, NULL, 0, &got, NULL, NULL);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof a) != 0) {
        sock_close(s);
        return SOCK_BAD;
    }
    return s;
}

static uint16_t sock_port(sock_t s)
{
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    if (getsockname(s, (struct sockaddr *)&a, &l) != 0)
        return 0;
    return ntohs(a.sin_port);
}

static int addr_parse(const char *s, struct sockaddr_in *a)
{
    char host[128];
    int port = WR_NET_PORT;
    snprintf(host, sizeof host, "%s", s);
    char *c = strrchr(host, ':');
    if (c) {
        *c = 0;
        port = atoi(c + 1);
    }
    if (port <= 0 || port > 65535 || !net_init())
        return 0;
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &a->sin_addr) == 1)
        return 1;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res)
        return 0;
    a->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 1;
}

static int addr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void raw_send(wr_net *n, const struct sockaddr_in *to, const uint8_t *d, int len)
{
    if (n->sim_loss && rand() % 100 < n->sim_loss)
        return;
    if (n->sim_lag) {
        delayed *q = malloc(sizeof *q);
        if (!q || len > (int)sizeof q->d) {
            free(q);
            return;
        }
        int jitter = n->sim_lag / 4;
        q->at_ms = wr_time_ms() + (uint32_t)(n->sim_lag + (jitter ? rand() % (2 * jitter + 1) - jitter : 0));
        q->to = *to;
        q->len = len;
        memcpy(q->d, d, (size_t)len);
        q->next = n->dq;
        n->dq = q;
        return;
    }
    sendto(n->s, (const char *)d, len, 0, (const struct sockaddr *)to, sizeof *to);
}

static void delayed_flush(wr_net *n, uint32_t now)
{
    delayed **pp = &n->dq;
    while (*pp) {
        delayed *q = *pp;
        if ((int32_t)(now - q->at_ms) >= 0) {
            sendto(n->s, (const char *)q->d, q->len, 0, (const struct sockaddr *)&q->to, sizeof q->to);
            *pp = q->next;
            free(q);
        } else {
            pp = &q->next;
        }
    }
}

/* ---- events ------------------------------------------------------------------------------------------------ */

static void ev_push(wr_net *n, int kind, int peer_id, int reason, const void *data, int len)
{
    ev_node *e = calloc(1, sizeof *e);
    if (!e)
        return;
    if (len > 0) {
        e->buf = malloc((size_t)len);
        if (!e->buf) {
            free(e);
            return;
        }
        memcpy(e->buf, data, (size_t)len);
    }
    e->ev.kind = kind;
    e->ev.peer = peer_id;
    e->ev.reason = reason;
    e->ev.data = e->buf;
    e->ev.len = len;
    if (n->evq_tail)
        n->evq_tail->next = e;
    else
        n->evq = e;
    n->evq_tail = e;
}

/* ---- packets ----------------------------------------------------------------------------------------------- */

static int hdr(uint8_t *d, int type)
{
    d[0] = 'G';
    d[1] = '2';
    d[2] = PROTO;
    d[3] = (uint8_t)type;
    return 4;
}

static void put16(uint8_t *d, uint16_t v) { d[0] = (uint8_t)v; d[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *d, uint32_t v) { put16(d, (uint16_t)v); put16(d + 2, (uint16_t)(v >> 16)); }
static uint16_t get16(const uint8_t *d) { return (uint16_t)(d[0] | d[1] << 8); }
static uint32_t get32(const uint8_t *d) { return get16(d) | (uint32_t)get16(d + 2) << 16; }

static void send_small(wr_net *n, const struct sockaddr_in *to, int type, const void *body, int blen)
{
    uint8_t d[DGRAM + 16];
    int o = hdr(d, type);
    if (blen > 0)
        memcpy(d + o, body, (size_t)blen);
    raw_send(n, to, d, o + blen);
}

static peer *link_of(wr_net *n, int id)   /* the link a message to peer id goes over */
{
    if (n->host)
        return id >= 2 && id <= WR_NET_MAX_PEERS && n->p[id].on ? &n->p[id] : NULL;
    return n->p[1].on ? &n->p[1] : NULL;
}

static void link_send_data(wr_net *n, peer *l, int from, int to, int flags, const uint8_t *data, int len)
{
    pkt *k = malloc(sizeof *k);
    if (!k)
        return;
    int o = hdr(k->d, T_DATA);
    k->d[o++] = (uint8_t)from;
    k->d[o++] = (uint8_t)to;
    k->d[o++] = (uint8_t)flags;
    uint16_t seq = 0;
    if (flags & F_REL)
        seq = l->tx_seq++;
    put16(k->d + o, seq);
    o += 2;
    memcpy(k->d + o, data, (size_t)len);
    k->len = o + len;
    k->seq = seq;
    k->sent_ms = k->first_ms = wr_time_ms();
    if (!(flags & F_REL)) {
        raw_send(n, &l->addr, k->d, k->len);
        free(k);
        return;
    }
    k->sent = l->inflight < SEND_WIN;
    if (k->sent) {
        raw_send(n, &l->addr, k->d, k->len);
        l->inflight++;
    }
    k->next = NULL;
    pkt **pp = &l->unacked;   /* keep the order: resends go oldest first */
    while (*pp)
        pp = &(*pp)->next;
    *pp = k;
}

/* one message over one link: in parts when it is bigger than a datagram (reliable only) */
static int link_send_msg(wr_net *n, peer *l, int from, int to, int extra, const uint8_t *data, int len, int reliable)
{
    if (!reliable) {
        if (len > PART)
            return 0;
        link_send_data(n, l, from, to, extra | F_FIRST | F_LAST, data, len);
        return 1;
    }
    int off = 0;
    do {
        int part = len - off > PART ? PART : len - off;
        int f = extra | F_REL | (off == 0 ? F_FIRST : 0) | (off + part == len ? F_LAST : 0);
        link_send_data(n, l, from, to, f, data + off, part);
        off += part;
    } while (off < len);
    return 1;
}

static void peer_clear(peer *l)
{
    while (l->unacked) {
        pkt *k = l->unacked;
        l->unacked = k->next;
        free(k);
    }
    l->inflight = 0;
    for (int i = 0; i < WIN; i++) {
        free(l->win[i]);
        l->win[i] = NULL;
    }
    free(l->asm_buf);
    l->asm_buf = NULL;
    l->asm_len = 0;
    l->on = 0;
}

static void peer_start(peer *l, const struct sockaddr_in *a, const char *name)
{
    peer_clear(l);
    memset(l, 0, sizeof *l);
    l->on = 1;
    if (a)
        l->addr = *a;
    snprintf(l->name, sizeof l->name, "%s", name ? name : "");
    l->last_rx_ms = l->last_ping_ms = wr_time_ms();
    l->rtt = -1;
}

static void host_tell_peer(wr_net *n, int id, int on, int reason)
{
    uint8_t b[3 + WR_NET_NAME];
    b[0] = (uint8_t)id;
    b[1] = (uint8_t)on;
    b[2] = (uint8_t)reason;
    memcpy(b + 3, n->p[id].name, WR_NET_NAME);
    for (int g = 2; g <= WR_NET_MAX_PEERS; g++)
        if (n->p[g].on && g != id)
            link_send_msg(n, &n->p[g], 0, g, 0, b, sizeof b, 1);   /* from 0 = the session itself */
}

static void drop_peer(wr_net *n, int id, int reason)
{
    if (!n->p[id].on)
        return;
    if (n->host) {
        peer_clear(&n->p[id]);
        n->p[id].on = 0;
        ev_push(n, WR_NET_EV_LEFT, id, reason, NULL, 0);
        host_tell_peer(n, id, 0, reason);
        wr_log("net: player %d left (%s)", id, reason == WR_NET_LEFT_TIMEOUT ? "timeout" : "bye");
    } else if (id == 1) {   /* the host is gone: the session ends */
        peer_clear(&n->p[1]);
        for (int i = 2; i <= WR_NET_MAX_PEERS; i++)
            if (n->p[i].on) {
                n->p[i].on = 0;
                ev_push(n, WR_NET_EV_LEFT, i, WR_NET_LEFT_HOST_GONE, NULL, 0);
            }
        ev_push(n, WR_NET_EV_LEFT, 1, reason == WR_NET_LEFT_BYE ? WR_NET_LEFT_BYE : WR_NET_LEFT_HOST_GONE, NULL, 0);
        wr_log("net: the host is gone");
    }
}

/* a whole message arrived over link l (from the peer 'from' to 'to'): ours, or the host passes it on */
static void deliver(wr_net *n, int from, int to, int flags, const uint8_t *d, int len)
{
    if (n->host && to != 1) {   /* to another guest, or to everyone */
        for (int g = 2; g <= WR_NET_MAX_PEERS; g++)
            if (n->p[g].on && g != from && (to == 0 || to == g))
                link_send_msg(n, &n->p[g], from, g, 0, d, len, (flags & F_REL) != 0);
        if (to != 0)
            return;
    }
    if (from == 0 && !n->host) {   /* the session's own messages (host -> guest) */
        if (flags & F_SDATA) {
            n->slen = len < WR_NET_SDATA ? len : WR_NET_SDATA;
            memcpy(n->sdata, d, (size_t)n->slen);
            ev_push(n, WR_NET_EV_SDATA, 1, 0, n->sdata, n->slen);
        } else if (len >= 3 + WR_NET_NAME) {   /* PEER */
            int id = d[0];
            if (id >= 2 && id <= WR_NET_MAX_PEERS) {
                if (d[1]) {
                    peer_start(&n->p[id], NULL, (const char *)d + 3);
                    n->p[id].name[WR_NET_NAME - 1] = 0;
                    ev_push(n, WR_NET_EV_JOINED, id, 0, NULL, 0);
                } else if (n->p[id].on) {
                    n->p[id].on = 0;
                    ev_push(n, WR_NET_EV_LEFT, id, d[2], NULL, 0);
                }
            }
        }
        return;
    }
    ev_push(n, WR_NET_EV_DATA, from, 0, d, len);
}

/* a DATA datagram over link l (whose peer id is lid) */
static void on_data(wr_net *n, peer *l, int lid, const uint8_t *d, int len)
{
    if (len < 5)
        return;
    int from = d[0], to = d[1], flags = d[2];
    uint16_t seq = get16(d + 3);
    const uint8_t *pl = d + 5;
    int plen = len - 5;
    if (n->host)
        from = lid;   /* a guest cannot speak for another */
    if (!(flags & F_REL)) {
        deliver(n, from, to, flags, pl, plen);
        return;
    }
    {   /* acknowledge at once (also a repeat: our ACK may have been lost) */
        uint8_t a[2];
        put16(a, seq);
        send_small(n, &l->addr, T_ACK, a, 2);
    }
    int16_t ahead = (int16_t)(seq - l->rx_next);
    if (ahead < 0 || ahead >= WIN)
        return;   /* old (a repeat) or far ahead */
    int slot = seq % WIN;
    if (!l->win[slot]) {
        l->win[slot] = malloc((size_t)len);
        if (!l->win[slot])
            return;
        memcpy(l->win[slot], d, (size_t)len);
        l->win_len[slot] = len;
    }
    /* deliver everything in order from rx_next on */
    for (;;) {
        int s = l->rx_next % WIN;
        uint8_t *w = l->win[s];
        if (!w)
            break;
        int wl = l->win_len[s];
        l->win[s] = NULL;
        l->rx_next++;
        int wfrom = n->host ? lid : w[0], wto = w[1], wf = w[2];
        const uint8_t *wp = w + 5;
        int wpl = wl - 5;
        if (wf & F_FIRST) {
            free(l->asm_buf);
            l->asm_buf = NULL;
            l->asm_len = 0;
        }
        if ((wf & F_FIRST) && (wf & F_LAST)) {
            deliver(n, wfrom, wto, wf, wp, wpl);
        } else if (l->asm_len + wpl <= WR_NET_MAX_MSG) {
            uint8_t *nb = realloc(l->asm_buf, (size_t)(l->asm_len + wpl));
            if (nb) {
                memcpy(nb + l->asm_len, wp, (size_t)wpl);
                l->asm_buf = nb;
                l->asm_len += wpl;
                if (wf & F_LAST) {
                    deliver(n, wfrom, wto, wf, l->asm_buf, l->asm_len);
                    free(l->asm_buf);
                    l->asm_buf = NULL;
                    l->asm_len = 0;
                }
            }
        }
        free(w);
    }
}

static void on_ack(peer *l, uint16_t seq)
{
    uint32_t now = wr_time_ms();
    for (pkt **pp = &l->unacked; *pp; pp = &(*pp)->next)
        if ((*pp)->seq == seq) {
            pkt *k = *pp;
            if (!k->sent)
                return;   /* cannot be: not sent yet */
            if (k->sent_ms == k->first_ms) {   /* not resent: a clean round-trip sample */
                int r = (int)(now - k->sent_ms);
                l->rtt = l->rtt < 0 ? r : (l->rtt * 7 + r) / 8;
            }
            l->inflight--;
            *pp = k->next;
            free(k);
            return;
        }
}

static int peer_by_addr(wr_net *n, const struct sockaddr_in *a)
{
    for (int i = 1; i <= WR_NET_MAX_PEERS; i++)
        if (n->p[i].on && addr_eq(&n->p[i].addr, a))
            return i;
    return 0;
}

static char g_ver_text[WR_NET_VER] = "";
void wr_net_set_version_text(const char *ver) { snprintf(g_ver_text, sizeof g_ver_text, "%s", ver ? ver : ""); }

static void host_on_hello(wr_net *n, const struct sockaddr_in *from, const uint8_t *d, int len)
{
    if (len < 4 + WR_NET_NAME)
        return;
    int id = peer_by_addr(n, from);
    if (!id) {
        const char *why = NULL;
        int code = 0;
        char vmsg[128];
        if (get32(d) != n->build) {   /* the newer side has to update: say which */
            char gv[WR_NET_VER] = "an older version";
            if (len >= 4 + WR_NET_NAME + WR_NET_VER && d[4 + WR_NET_NAME]) {
                memcpy(gv, d + 4 + WR_NET_NAME, WR_NET_VER);
                gv[WR_NET_VER - 1] = 0;
            }
            const char *hv = g_ver_text[0] ? g_ver_text : "another version";
            if (get32(d) < n->build)
                snprintf(vmsg, sizeof vmsg, "The host has %s, you have %s - please update", hv, gv);
            else
                snprintf(vmsg, sizeof vmsg, "The host has %s, you have %s - the host needs to update", hv, gv);
            why = vmsg, code = WR_NET_FAIL_VERSION;
            wr_log("net: refused %s - network version %u, ours %u", gv, get32(d), n->build);
        }
        else if (n->started)
            why = "the game has started", code = WR_NET_FAIL_STARTED;
        else if (wr_net_count(n) >= n->max)
            why = "the game is full", code = WR_NET_FAIL_FULL;
        if (why) {
            uint8_t b[160];
            b[0] = (uint8_t)code;
            int l = snprintf((char *)b + 1, sizeof b - 1, "%s", why);
            send_small(n, from, T_REFUSE, b, 1 + l + 1);
            return;
        }
        for (int i = 2; i <= WR_NET_MAX_PEERS && !id; i++)
            if (!n->p[i].on)
                id = i;
        if (!id)
            return;
        char nm[WR_NET_NAME];
        memcpy(nm, d + 4, WR_NET_NAME);
        nm[WR_NET_NAME - 1] = 0;
        peer_start(&n->p[id], from, nm);
        wr_log("net: player %d '%s' joined from %s:%u", id, nm, inet_ntoa(from->sin_addr), ntohs(from->sin_port));
        host_tell_peer(n, id, 1, 0);
        ev_push(n, WR_NET_EV_JOINED, id, 0, NULL, 0);
    }
    /* WELCOME (again, if the first was lost): unreliable - the guest repeats HELLO until it comes */
    uint8_t b[DGRAM];
    int o = 0;
    b[o++] = (uint8_t)id;
    b[o++] = (uint8_t)n->max;
    put16(b + o, (uint16_t)n->slen);
    o += 2;
    memcpy(b + o, n->sdata, (size_t)n->slen);
    o += n->slen;
    for (int i = 1; i <= WR_NET_MAX_PEERS && o + 1 + WR_NET_NAME <= DGRAM - 8; i++)
        if (n->p[i].on && i != id) {
            b[o++] = (uint8_t)i;
            memcpy(b + o, n->p[i].name, WR_NET_NAME);
            o += WR_NET_NAME;
        }
    send_small(n, from, T_WELCOME, b, o);
}

static void guest_on_welcome(wr_net *n, const uint8_t *d, int len)
{
    if (!n->joining || len < 4)
        return;
    int id = d[0], slen = get16(d + 2);
    if (id < 2 || id > WR_NET_MAX_PEERS || 4 + slen > len)
        return;
    n->joining = 0;
    n->self = id;
    n->max = d[1];
    n->slen = slen < WR_NET_SDATA ? slen : WR_NET_SDATA;
    memcpy(n->sdata, d + 4, (size_t)n->slen);
    ev_push(n, WR_NET_EV_CONNECTED, id, 0, n->sdata, n->slen);
    ev_push(n, WR_NET_EV_JOINED, 1, 0, NULL, 0);
    for (int o = 4 + slen; o + 1 + WR_NET_NAME <= len; o += 1 + WR_NET_NAME) {
        int pid = d[o];
        if (pid >= 2 && pid <= WR_NET_MAX_PEERS && pid != id) {
            peer_start(&n->p[pid], NULL, (const char *)d + o + 1);
            n->p[pid].name[WR_NET_NAME - 1] = 0;
            ev_push(n, WR_NET_EV_JOINED, pid, 0, NULL, 0);
        }
    }
    wr_log("net: joined as player %d of %d", id, n->max);
}

static void on_packet(wr_net *n, const struct sockaddr_in *from, const uint8_t *d, int len)
{
    if (len < 4 || d[0] != 'G' || d[1] != '2' || d[2] != PROTO)
        return;
    int type = d[3];
    const uint8_t *b = d + 4;
    int bl = len - 4;
    if (type == T_ASK) {   /* LAN search */
        if (!n->host)
            return;
        uint8_t t[8 + WR_NET_NAME + WR_NET_VER];
        put32(t, n->build);
        t[4] = (uint8_t)wr_net_count(n);
        t[5] = (uint8_t)n->max;
        t[6] = (uint8_t)n->started;
        t[7] = 0;
        memcpy(t + 8, n->name, WR_NET_NAME);
        memset(t + 8 + WR_NET_NAME, 0, WR_NET_VER);
        memcpy(t + 8 + WR_NET_NAME, g_ver_text, strlen(g_ver_text));
        send_small(n, from, T_TELL, t, sizeof t);
        return;
    }
    if (n->host && type == T_HELLO) {
        host_on_hello(n, from, b, bl);
        return;
    }
    int lid = n->host ? peer_by_addr(n, from) : (addr_eq(from, &n->p[1].addr) ? 1 : 0);
    if (!n->host && type == T_WELCOME && addr_eq(from, &n->p[1].addr)) {
        guest_on_welcome(n, b, bl);
        n->p[1].last_rx_ms = wr_time_ms();
        return;
    }
    if (!n->host && type == T_REFUSE && n->joining && addr_eq(from, &n->p[1].addr)) {
        n->joining = 0;
        n->p[1].on = 0;
        ev_push(n, WR_NET_EV_FAILED, 0, bl > 0 ? b[0] : 0, bl > 1 ? b + 1 : NULL, bl > 1 ? bl - 1 : 0);
        return;
    }
    if (!lid || n->joining)
        return;
    peer *l = &n->p[lid];
    l->last_rx_ms = wr_time_ms();
    switch (type) {
    case T_DATA: on_data(n, l, lid, b, bl); break;
    case T_ACK: if (bl >= 2) on_ack(l, get16(b)); break;
    case T_PING: send_small(n, from, T_PONG, b, bl >= 4 ? 4 : 0); break;
    case T_PONG:
        if (bl >= 4) {
            int r = (int)(wr_time_ms() - get32(b));
            l->rtt = l->rtt < 0 ? r : (l->rtt * 7 + r) / 8;
        }
        break;
    case T_BYE: drop_peer(n, lid, WR_NET_LEFT_BYE); break;
    default: break;
    }
}

/* resends, pings, timeouts, the guest's HELLO */
static void tick(wr_net *n)
{
    uint32_t now = wr_time_ms();
    delayed_flush(n, now);
    if (n->joining) {
        if (now - n->join_t0 > JOIN_GIVEUP_MS) {
            n->joining = 0;
            n->p[1].on = 0;
            const char *t = "no answer from the host";
            ev_push(n, WR_NET_EV_FAILED, 0, WR_NET_FAIL_TIMEOUT, t, (int)strlen(t) + 1);
        } else if (now - n->hello_ms >= HELLO_MS) {
            uint8_t b[4 + WR_NET_NAME + WR_NET_VER];
            put32(b, n->build);
            memcpy(b + 4, n->name, WR_NET_NAME);
            memset(b + 4 + WR_NET_NAME, 0, WR_NET_VER);
            memcpy(b + 4 + WR_NET_NAME, g_ver_text, strlen(g_ver_text));
            send_small(n, &n->p[1].addr, T_HELLO, b, sizeof b);
            n->hello_ms = now;
        }
        return;
    }
    for (int i = 1; i <= WR_NET_MAX_PEERS; i++) {
        peer *l = &n->p[i];
        if (!l->on || (n->host && i == 1) || (!n->host && i != 1))
            continue;   /* links: the host's guests, or a guest's host */
        if (now - l->last_rx_ms > WR_NET_TIMEOUT_MS) {
            drop_peer(n, i, WR_NET_LEFT_TIMEOUT);
            continue;
        }
        if (now - l->last_ping_ms >= PING_MS) {
            uint8_t b[4];
            put32(b, now);
            send_small(n, &l->addr, T_PING, b, 4);
            l->last_ping_ms = now;
        }
        uint32_t rto = l->rtt < 0 ? 200u : (uint32_t)(l->rtt * 2 + 30);
        if (rto < 40)
            rto = 40;
        if (rto > 1000)
            rto = 1000;
        int burst = 0;
        for (pkt *k = l->unacked; k; k = k->next) {
            if (!k->sent) {   /* room in the window again: the queue goes out */
                if (l->inflight >= SEND_WIN)
                    break;
                raw_send(n, &l->addr, k->d, k->len);
                k->sent = 1;
                k->sent_ms = k->first_ms = now;
                l->inflight++;
            } else if (now - k->sent_ms >= rto && burst < SEND_WIN) {
                raw_send(n, &l->addr, k->d, k->len);
                k->sent_ms = now;
                burst++;
            }
        }
    }
}

/* ---- public ------------------------------------------------------------------------------------------------ */

static wr_net *net_new(void)
{
    wr_net *n = calloc(1, sizeof *n);
    if (!n)
        return NULL;
    const char *e = getenv("WR_NET_SIM_LOSS");
    n->sim_loss = e ? atoi(e) : 0;
    e = getenv("WR_NET_SIM_LAG");
    n->sim_lag = e ? atoi(e) : 0;
    if (n->sim_loss || n->sim_lag)
        wr_log("net: simulated %d %% loss, %d ms lag", n->sim_loss, n->sim_lag);
    return n;
}

wr_net *wr_net_host(uint16_t port, const char *name, uint32_t build, int max_players, const void *sdata, int slen)
{
    wr_net *n = net_new();
    if (!n)
        return NULL;
    n->s = SOCK_BAD;
    for (int k = 0; k < 8 && n->s == SOCK_BAD; k++)
        n->s = sock_open(port ? port : (uint16_t)(WR_NET_PORT + k), 1);
    if (n->s == SOCK_BAD) {
        free(n);
        wr_log("net: no UDP port to host on");
        return NULL;
    }
    n->port = sock_port(n->s);
    n->host = 1;
    n->self = 1;
    n->build = build;
    n->max = max_players < 2 ? 2 : max_players > WR_NET_MAX_PEERS ? WR_NET_MAX_PEERS : max_players;
    snprintf(n->name, sizeof n->name, "%s", name ? name : "");
    peer_start(&n->p[1], NULL, name);
    wr_net_set_sdata(n, sdata, slen);
    wr_log("net: hosting '%s' on UDP %u, up to %d players", n->name, n->port, n->max);
    return n;
}

wr_net *wr_net_join(const char *where, const char *name, uint32_t build)
{
    struct sockaddr_in a;
    char buf[64];
    if (wr_net_code_parse(where, buf, sizeof buf))
        where = buf;
    if (!addr_parse(where, &a))
        return NULL;
    wr_net *n = net_new();
    if (!n)
        return NULL;
    n->s = sock_open(0, 0);
    if (n->s == SOCK_BAD) {
        free(n);
        return NULL;
    }
    n->port = sock_port(n->s);
    n->build = build;
    n->joining = 1;
    n->join_t0 = wr_time_ms();
    n->hello_ms = n->join_t0 - HELLO_MS;
    snprintf(n->name, sizeof n->name, "%s", name ? name : "");
    peer_start(&n->p[1], &a, "");
    wr_log("net: joining %s:%u", inet_ntoa(a.sin_addr), ntohs(a.sin_port));
    return n;
}

void wr_net_close(wr_net *n)
{
    if (!n)
        return;
    for (int i = 1; i <= WR_NET_MAX_PEERS; i++)
        if (n->p[i].on && ((n->host && i >= 2) || (!n->host && i == 1)))
            for (int k = 0; k < 3; k++)   /* three times: the BYE has no ACK */
                sendto(n->s, "G2\x01\x09", 4, 0, (const struct sockaddr *)&n->p[i].addr, sizeof n->p[i].addr);
    for (int i = 0; i <= WR_NET_MAX_PEERS; i++)
        peer_clear(&n->p[i]);
    while (n->evq) {
        ev_node *e = n->evq;
        n->evq = e->next;
        free(e->buf);
        free(e);
    }
    while (n->dq) {
        delayed *q = n->dq;
        n->dq = q->next;
        free(q);
    }
    free(n->ev_hold);
    sock_close(n->s);
    free(n);
}

int wr_net_poll(wr_net *n, wr_net_event *ev)
{
    if (!n)
        return 0;
    free(n->ev_hold);
    n->ev_hold = NULL;
    if (!n->evq) {   /* read the socket only when the queue is empty: one call drains it, then the events */
        uint8_t d[DGRAM + 64];
        for (int k = 0; k < 512; k++) {
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            int r = (int)recvfrom(n->s, (char *)d, sizeof d, 0, (struct sockaddr *)&from, &fl);
            if (r <= 0)
                break;
            if (n->sim_loss && rand() % 100 < n->sim_loss)
                continue;
            on_packet(n, &from, d, r);
        }
        tick(n);
    }
    ev_node *e = n->evq;
    if (!e) {
        memset(ev, 0, sizeof *ev);
        return 0;
    }
    n->evq = e->next;
    if (!n->evq)
        n->evq_tail = NULL;
    *ev = e->ev;
    n->ev_hold = e->buf;
    free(e);
    return 1;
}

int wr_net_send(wr_net *n, int to, const void *data, int len, int reliable)
{
    if (!n || n->joining || len < 0 || len > WR_NET_MAX_MSG || to < 0 || to > WR_NET_MAX_PEERS)
        return 0;
    if (to == n->self)
        return 0;
    if (n->host) {
        int any = 0;
        for (int g = 2; g <= WR_NET_MAX_PEERS; g++)
            if (n->p[g].on && (to == 0 || to == g))
                any |= link_send_msg(n, &n->p[g], 1, g, 0, (const uint8_t *)data, len, reliable);
        return any;
    }
    peer *l = link_of(n, to);
    return l ? link_send_msg(n, l, n->self, to, 0, (const uint8_t *)data, len, reliable) : 0;
}

int wr_net_self(const wr_net *n) { return n ? n->self : 0; }
int wr_net_is_host(const wr_net *n) { return n && n->host; }
int wr_net_peer_on(const wr_net *n, int id) { return n && id >= 1 && id <= WR_NET_MAX_PEERS && n->p[id].on && !(id == 1 && n->joining); }
const char *wr_net_peer_name(const wr_net *n, int id)
{
    return wr_net_peer_on(n, id) ? n->p[id].name : "";
}
int wr_net_peer_rtt(const wr_net *n, int id)
{
    if (!n || id < 1 || id > WR_NET_MAX_PEERS)
        return -1;
    if (n->host)
        return id == 1 ? 0 : n->p[id].rtt;
    return id == n->self ? 0 : n->p[1].rtt;   /* a guest knows its link to the host */
}
int wr_net_count(const wr_net *n)
{
    int c = 0;
    for (int i = 1; n && i <= WR_NET_MAX_PEERS; i++)
        c += wr_net_peer_on(n, i);
    if (n && !n->host && n->self && !n->p[n->self].on)
        c++;   /* a guest's own slot is not a link */
    return c;
}
void wr_net_set_started(wr_net *n, int started) { if (n) n->started = started != 0; }
void wr_net_set_sdata(wr_net *n, const void *sdata, int slen)
{
    if (!n || !n->host)
        return;
    n->slen = slen < 0 ? 0 : slen > WR_NET_SDATA ? WR_NET_SDATA : slen;
    if (n->slen)
        memcpy(n->sdata, sdata, (size_t)n->slen);
    for (int g = 2; g <= WR_NET_MAX_PEERS; g++)
        if (n->p[g].on)
            link_send_msg(n, &n->p[g], 0, g, F_SDATA, n->sdata, n->slen, 1);
}
void wr_net_kick(wr_net *n, int id)
{
    if (!n || !n->host || id < 2 || id > WR_NET_MAX_PEERS || !n->p[id].on)
        return;
    sendto(n->s, "G2\x01\x09", 4, 0, (const struct sockaddr *)&n->p[id].addr, sizeof n->p[id].addr);
    drop_peer(n, id, WR_NET_LEFT_KICKED);
}
uint16_t wr_net_port(const wr_net *n) { return n ? n->port : 0; }

/* ---- LAN search -------------------------------------------------------------------------------------------- */

static sock_t g_lan = SOCK_BAD;
static uint32_t g_lan_ask_ms;
#define LAN_MAX 32
static struct { wr_net_lan_entry e; uint32_t seen_ms; int on; } g_lan_list[LAN_MAX];

static struct sockaddr_in g_lan_extra[4];
static int g_lan_nextra;

void wr_net_lan_add(const char *where)
{
    char buf[64];
    struct sockaddr_in a;
    if (wr_net_code_parse(where, buf, sizeof buf))
        where = buf;
    if (!addr_parse(where, &a))
        return;
    for (int i = 0; i < g_lan_nextra; i++)
        if (addr_eq(&g_lan_extra[i], &a))
            return;
    if (g_lan_nextra < 4)
        g_lan_extra[g_lan_nextra++] = a;
    else
        g_lan_extra[3] = a;
}

static void lan_ask(void)
{
    uint8_t d[4] = { 'G', '2', PROTO, T_ASK };
    for (int i = 0; i < g_lan_nextra; i++)
        sendto(g_lan, (const char *)d, 4, 0, (const struct sockaddr *)&g_lan_extra[i], sizeof g_lan_extra[i]);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    for (int k = 0; k < 8; k++) {   /* the ports a host may have taken */
        a.sin_port = htons((uint16_t)(WR_NET_PORT + k));
        a.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        sendto(g_lan, (const char *)d, 4, 0, (const struct sockaddr *)&a, sizeof a);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   /* a host on this machine (tests) */
        sendto(g_lan, (const char *)d, 4, 0, (const struct sockaddr *)&a, sizeof a);
    }
    g_lan_ask_ms = wr_time_ms();
}

int wr_net_lan_start(void)
{
    if (g_lan == SOCK_BAD)
        g_lan = sock_open(0, 1);
    if (g_lan == SOCK_BAD)
        return 0;
    memset(g_lan_list, 0, sizeof g_lan_list);
    lan_ask();
    return 1;
}

int wr_net_lan_list(wr_net_lan_entry *out, int max)
{
    if (g_lan == SOCK_BAD)
        return 0;
    uint32_t now = wr_time_ms();
    uint8_t d[256];
    for (int k = 0; k < 64; k++) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int r = (int)recvfrom(g_lan, (char *)d, sizeof d, 0, (struct sockaddr *)&from, &fl);
        if (r <= 0)
            break;
        if (r < 4 + 8 + WR_NET_NAME || d[0] != 'G' || d[1] != '2' || d[2] != PROTO || d[3] != T_TELL)
            continue;
        char addr[48];
        snprintf(addr, sizeof addr, "%s:%u", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
        int slot = -1;
        for (int i = 0; i < LAN_MAX; i++)
            if (g_lan_list[i].on && !strcmp(g_lan_list[i].e.addr, addr))
                slot = i;
        for (int i = 0; i < LAN_MAX && slot < 0; i++)
            if (!g_lan_list[i].on)
                slot = i;
        if (slot < 0)
            continue;
        wr_net_lan_entry *e = &g_lan_list[slot].e;
        memset(e, 0, sizeof *e);
        snprintf(e->addr, sizeof e->addr, "%s", addr);
        e->build = get32(d + 4);
        e->players = d[8];
        e->max_players = d[9];
        e->started = d[10];
        memcpy(e->name, d + 12, WR_NET_NAME);
        e->name[WR_NET_NAME - 1] = 0;
        if (r >= 4 + 8 + WR_NET_NAME + WR_NET_VER) {
            memcpy(e->ver, d + 12 + WR_NET_NAME, WR_NET_VER);
            e->ver[WR_NET_VER - 1] = 0;
        }
        g_lan_list[slot].on = 1;
        g_lan_list[slot].seen_ms = now;
    }
    if (now - g_lan_ask_ms >= 1000)
        lan_ask();
    int c = 0;
    for (int i = 0; i < LAN_MAX; i++) {
        if (!g_lan_list[i].on)
            continue;
        if (now - g_lan_list[i].seen_ms > 4000) {   /* gone */
            g_lan_list[i].on = 0;
            continue;
        }
        if (c < max) {
            out[c] = g_lan_list[i].e;
            out[c].age_ms = now - g_lan_list[i].seen_ms;
            c++;
        }
    }
    return c;
}

void wr_net_lan_stop(void)
{
    if (g_lan != SOCK_BAD)
        sock_close(g_lan);
    g_lan = SOCK_BAD;
    g_lan_nextra = 0;
}

/* ---- join codes -------------------------------------------------------------------------------------------- */

static const char k_b32[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";   /* Crockford: no I L O U */

static int b32_val(char c)
{
    if (c >= 'a' && c <= 'z')
        c = (char)(c - 32);
    if (c == 'O') c = '0';
    if (c == 'I' || c == 'L') c = '1';
    const char *p = strchr(k_b32, c);
    return c && p ? (int)(p - k_b32) : -1;
}

/* 48 bits (address, port) + a 12-bit check = 60 bits = 12 letters: XXXX-XXXX-XXXX (three fours: maintainer
 * 2026-12-05); the 11-letter codes of before (a 7-bit check) are still read */
static uint32_t code_check(uint64_t v, int bits)
{
    uint32_t c = 0, m = (1u << bits) - 1;
    for (int i = 0; i < 6; i++)
        c = (c * (bits == 7 ? 31u : 131u) + (uint32_t)((v >> (8 * i)) & 0xFF)) & m;
    return c;
}

int wr_net_code_make(const char *addr, char *out, size_t cap)
{
    struct sockaddr_in a;
    if (!addr_parse(addr, &a) || cap < 15)
        return 0;
    uint64_t v = (uint64_t)ntohl(a.sin_addr.s_addr) << 16 | ntohs(a.sin_port);
    v = v << 12 | code_check(v, 12);
    char t[12];
    for (int i = 11; i >= 0; i--) {
        t[i] = k_b32[v & 31];
        v >>= 5;
    }
    snprintf(out, cap, "%.4s-%.4s-%.4s", t, t + 4, t + 8);
    return 1;
}

int wr_net_code_parse(const char *code, char *addr, size_t cap)
{
    uint64_t v = 0;
    int n = 0;
    for (const char *c = code; *c; c++) {
        if (*c == '-' || *c == ' ')
            continue;
        int d = b32_val(*c);
        if (d < 0 || n >= 12)
            return 0;
        v = v << 5 | (uint64_t)d;
        n++;
    }
    int bits = n == 12 ? 12 : n == 11 ? 7 : 0;
    if (!bits)
        return 0;
    uint32_t chk = (uint32_t)(v & ((1u << bits) - 1));
    v >>= bits;
    if (code_check(v, bits) != chk)
        return 0;
    uint32_t ip = (uint32_t)(v >> 16);
    snprintf(addr, cap, "%u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
             (unsigned)(v & 0xFFFF));
    return 1;
}

/* symbol codes (maintainer 2026-12-05: 8 symbols of 31, no server): (address << 3 | port - WR_NET_PORT) << 4 | check
 * = 39 bits < 31^8, written in base 31, the first symbol the highest */
static uint32_t sym_check(uint64_t v)
{
    uint32_t c = 0;
    for (int i = 0; i < 5; i++)
        c = c * 31 + (uint32_t)((v >> (8 * i)) & 0xFF);
    return (c ^ c >> 4 ^ c >> 8 ^ c >> 12) & 15;
}

int wr_net_sym_make(const char *addr, uint8_t out[WR_NET_SYM_PLACES])
{
    struct sockaddr_in a;
    if (!addr_parse(addr, &a))
        return 0;
    int k = (int)ntohs(a.sin_port) - WR_NET_PORT;
    if (k < 0 || k > 7)
        return 0;
    uint64_t v = (uint64_t)ntohl(a.sin_addr.s_addr) << 3 | (uint64_t)k;
    v = v << 4 | sym_check(v);
    for (int i = WR_NET_SYM_PLACES - 1; i >= 0; i--) {
        out[i] = (uint8_t)(v % WR_NET_SYM_COUNT);
        v /= WR_NET_SYM_COUNT;
    }
    return 1;
}

int wr_net_sym_parse(const uint8_t sym[WR_NET_SYM_PLACES], char *addr, size_t cap)
{
    uint64_t v = 0;
    for (int i = 0; i < WR_NET_SYM_PLACES; i++) {
        if (sym[i] >= WR_NET_SYM_COUNT)
            return 0;
        v = v * WR_NET_SYM_COUNT + sym[i];
    }
    if (v >> 39)
        return 0;
    uint32_t chk = (uint32_t)(v & 15);
    v >>= 4;
    if (sym_check(v) != chk)
        return 0;
    uint32_t ip = (uint32_t)(v >> 3);
    snprintf(addr, cap, "%u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
             (unsigned)(WR_NET_PORT + (v & 7)));
    return 1;
}

int wr_net_local_addr(char *out, size_t cap)
{
    /* the address a datagram towards the internet would leave from (no packet is sent by connect on UDP) */
    if (!net_init())
        return 0;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == SOCK_BAD)
        return 0;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    inet_pton(AF_INET, "8.8.8.8", &a.sin_addr);
    int ok = 0;
    if (connect(s, (struct sockaddr *)&a, sizeof a) == 0) {
        struct sockaddr_in me;
        socklen_t l = sizeof me;
        if (getsockname(s, (struct sockaddr *)&me, &l) == 0 && me.sin_addr.s_addr) {
            inet_ntop(AF_INET, &me.sin_addr, out, (socklen_t)cap);
            ok = 1;
        }
    }
    sock_close(s);
    return ok;
}
