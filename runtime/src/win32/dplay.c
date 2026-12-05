/*
 * winrecomp runtime - DirectPlay 3 (Unicode) and DirectPlayLobby 2 (Unicode) over wr_net (GTA 2 M9.2, 2026-12-05).
 *
 * Enough of IDirectPlay3W for a game that runs its own session browser and lobby (GTA 2, docs/re/multiplayer.md
 * of gta2_recomp): one connection (TCP/IP), sessions from the LAN search or one address, one group per session
 * whose data are the game's settings, players, Send/Receive, the system messages a lobby and a lockstep game read.
 *
 * Order: every change of the session (a player created, added to / removed from the group, destroyed, new group
 * data) is decided by the host and sent by it to everyone in one reliable stream, so all machines see the same
 * order - games number their players by the order of DPSYS_ADDPLAYERTOGROUP. A guest asks the host ('p', 'a',
 * 'x'); the host applies it and tells everyone ('P', 'A', 'D', 'X', 'G', 'Y'). A joining guest gets the whole state
 * first ('S'). Game messages ('M') go straight through wr_net (DPSEND_GUARANTEED = reliable, otherwise not).
 * A player whose machine is gone (wr_net timeout) is removed by the host like one that left.
 *
 * DPIDs: player = 0x100 + wr_net peer id; the group = 0x7F000001.
 */
#include "wr.h"
#include "platform/wr_net.h"

#include <SDL3/SDL.h>
#include <stdlib.h>
#include <string.h>

#define DP_OK 0u
#define DPERR_BUFFERTOOSMALL 0x8877001Eu
#define DPERR_NOMESSAGES 0x887700BEu
#define DPERR_INVALIDPLAYER 0x88770096u
#define DPERR_INVALIDGROUP 0x8877009Bu
#define DPERR_INVALIDPARAMS 0x80070057u
#define DPERR_GENERIC 0x80004005u
#define DPERR_UNAVAILABLE 0x88770078u
#define DPERR_NOCONNECTION 0x88770082u
#define DPERR_UNSUPPORTED 0x80004001u

#define DPSYS_CREATEPLAYERORGROUP 0x0003u
#define DPSYS_DESTROYPLAYERORGROUP 0x0005u
#define DPSYS_ADDPLAYERTOGROUP 0x0007u
#define DPSYS_DELETEPLAYERFROMGROUP 0x0021u
#define DPSYS_SESSIONLOST 0x0031u
#define DPSYS_SETPLAYERORGROUPDATA 0x0102u
#define DPSYS_CHAT 0x0109u

#define DPOPEN_JOIN 1u
#define DPOPEN_CREATE 2u
#define DPSEND_GUARANTEED 1u
#define DPSESSION_JOINDISABLED 0x20u
#define DPENUMSESSIONS_ASYNC 0x10u
#define DPESC_TIMEDOUT 1u

#define GROUP_ID 0x7F000001u
#define PID(peer) (0x100u + (uint32_t)(peer))
#define MAXP WR_NET_MAX_PEERS
#define NAMEW 32       /* UTF-16 units, with the 0 */
#define PDATA 1024     /* player / group data */

/* ---- the session state (the same on every machine) --------------------------------------------------------- */

typedef struct {
    int on, in_group, order;   /* order: when it joined the group (smaller = earlier) */
    uint16_t name[NAMEW];
    uint8_t data[PDATA];
    int dlen;
} dp_player;

static struct {
    wr_net *net;
    int host, ready, failed, closed_by_host;
    char sess_name[WR_NET_NAME];
    int max_players;
    int group_on;
    uint16_t group_name[NAMEW];
    uint8_t group_data[PDATA];
    int group_dlen;
    dp_player p[MAXP + 1];
    int order_next;
    uint32_t me;   /* our player's DPID, 0 = none yet */
} S;

static uint32_t g_build = 1;
static char g_target[64];        /* a host address from the game's address or from the port's menu ("" = LAN) */
static uint32_t g_dp_obj, g_lobby_obj;

void wr_dplay_set_build(uint32_t build) { g_build = build; }
void wr_dplay_set_target(const char *addr) { SDL_strlcpy(g_target, addr ? addr : "", sizeof g_target); }
int wr_dplay_session_count(void) { return S.net ? wr_net_count(S.net) : 0; }
int wr_dplay_is_open(void) { return S.net != NULL && S.ready; }
uint16_t wr_dplay_port(void) { return S.net && S.host ? wr_net_port(S.net) : 0; }

/* ---- queued messages for Receive --------------------------------------------------------------------------- */

typedef struct qmsg {
    struct qmsg *next;
    uint32_t from, to;
    int sys;          /* a system message: the layout is built at Receive time into the game's buffer */
    uint32_t type;    /* DPSYS_* */
    uint32_t id, id2; /* player / group ids */
    int ptype;        /* 0 group, 1 player */
    uint16_t name[NAMEW];
    int len;
    uint8_t data[];
} qmsg;

static qmsg *q_head, *q_tail;

static qmsg *q_new(int len)
{
    qmsg *m = calloc(1, sizeof *m + (size_t)(len > 0 ? len : 0));
    if (m)
        m->len = len;
    return m;
}

static void q_push(qmsg *m)
{
    if (!m)
        return;
    if (q_tail)
        q_tail->next = m;
    else
        q_head = m;
    q_tail = m;
}

static void q_clear(void)
{
    while (q_head) {
        qmsg *m = q_head;
        q_head = m->next;
        free(m);
    }
    q_tail = NULL;
}

static void q_sys(uint32_t type, int ptype, uint32_t id, uint32_t id2, const uint16_t *name, const void *d, int len)
{
    qmsg *m = q_new(len);
    if (!m)
        return;
    m->sys = 1;
    m->type = type;
    m->ptype = ptype;
    m->id = id;
    m->id2 = id2;
    if (name)
        memcpy(m->name, name, sizeof m->name);
    if (len > 0)
        memcpy(m->data, d, (size_t)len);
    q_push(m);
}

/* ---- wire -------------------------------------------------------------------------------------------------- */

static int wlen(const uint16_t *w)
{
    int n = 0;
    while (n < NAMEW - 1 && w[n])
        n++;
    return n;
}

static void w_from_guest(uint32_t va, uint16_t *out)
{
    memset(out, 0, NAMEW * 2);
    for (int i = 0; va && i < NAMEW - 1; i++) {
        uint16_t c = wr_rd16(va + 2u * (uint32_t)i);
        if (!c)
            break;
        out[i] = c;
    }
}

static void w_to_utf8(const uint16_t *w, char *out, int cap)
{
    int o = 0;
    for (int i = 0; w[i] && o < cap - 1; i++)
        out[o++] = w[i] < 128 ? (char)w[i] : '?';
    out[o] = 0;
}

/* a player record on the wire: u8 peer, u8 in_group, u8 namelen, u16 name[], u16 dlen, data */
static int put_player(uint8_t *b, int peer)
{
    dp_player *p = &S.p[peer];
    int o = 0, nl = wlen(p->name);
    b[o++] = (uint8_t)peer;
    b[o++] = (uint8_t)p->in_group;
    b[o++] = (uint8_t)nl;
    memcpy(b + o, p->name, (size_t)nl * 2);
    o += nl * 2;
    b[o++] = (uint8_t)p->dlen;
    b[o++] = (uint8_t)(p->dlen >> 8);
    memcpy(b + o, p->data, (size_t)p->dlen);
    return o + p->dlen;
}

static int get_player(const uint8_t *b, int len, int *peer_out)
{
    if (len < 5)
        return -1;
    int peer = b[0], nl = b[2], o = 3;
    if (peer < 1 || peer > MAXP || nl >= NAMEW || o + nl * 2 + 2 > len)
        return -1;
    dp_player *p = &S.p[peer];
    memset(p, 0, sizeof *p);
    p->on = 1;
    p->in_group = b[1];
    memcpy(p->name, b + o, (size_t)nl * 2);
    o += nl * 2;
    int dl = b[o] | b[o + 1] << 8;
    o += 2;
    if (dl > PDATA || o + dl > len)
        return -1;
    p->dlen = dl;
    memcpy(p->data, b + o, (size_t)dl);
    *peer_out = peer;
    return o + dl;
}

static void send_tag(int to, uint8_t tag, const uint8_t *b, int len)
{
    uint8_t *m = malloc((size_t)len + 1);
    if (!m)
        return;
    m[0] = tag;
    if (len)
        memcpy(m + 1, b, (size_t)len);
    wr_net_send(S.net, to, m, len + 1, 1);
    free(m);
}

/* ---- host: the authority over the session ------------------------------------------------------------------ */

static void host_add_to_group(int peer)
{
    dp_player *p = &S.p[peer];
    if (!p->on || p->in_group)
        return;
    p->in_group = 1;
    p->order = ++S.order_next;
    q_sys(DPSYS_ADDPLAYERTOGROUP, 1, GROUP_ID, PID(peer), NULL, NULL, 0);
    uint8_t b[1] = { (uint8_t)peer };
    send_tag(0, 'A', b, 1);
}

static void host_remove(int peer, int destroy)
{
    dp_player *p = &S.p[peer];
    if (!p->on)
        return;
    uint8_t b[1] = { (uint8_t)peer };
    if (p->in_group) {
        p->in_group = 0;
        q_sys(DPSYS_DELETEPLAYERFROMGROUP, 1, GROUP_ID, PID(peer), NULL, NULL, 0);
        send_tag(0, 'D', b, 1);
    }
    if (destroy) {
        q_sys(DPSYS_DESTROYPLAYERORGROUP, 1, PID(peer), 0, p->name, NULL, 0);
        send_tag(0, 'X', b, 1);
        p->on = 0;
    }
}

static void host_snapshot(int to)
{
    static uint8_t b[24 * 1024];
    int o = 0;
    b[o++] = (uint8_t)S.group_on;
    int gl = wlen(S.group_name);
    b[o++] = (uint8_t)gl;
    memcpy(b + o, S.group_name, (size_t)gl * 2);
    o += gl * 2;
    b[o++] = (uint8_t)S.group_dlen;
    b[o++] = (uint8_t)(S.group_dlen >> 8);
    memcpy(b + o, S.group_data, (size_t)S.group_dlen);
    o += S.group_dlen;
    /* group members in group order first, then the others */
    int done[MAXP + 1] = { 0 };
    for (;;) {
        int best = 0;
        for (int i = 1; i <= MAXP; i++)
            if (S.p[i].on && S.p[i].in_group && !done[i] && (!best || S.p[i].order < S.p[best].order))
                best = i;
        if (!best)
            break;
        done[best] = 1;
        o += put_player(b + o, best);
    }
    for (int i = 1; i <= MAXP; i++)
        if (S.p[i].on && !done[i])
            o += put_player(b + o, i);
    send_tag(to, 'S', b, o);
}

/* ---- the network pump -------------------------------------------------------------------------------------- */

static void on_msg(int from, const uint8_t *d, int len)
{
    if (len < 1)
        return;
    uint8_t tag = d[0];
    const uint8_t *b = d + 1;
    int bl = len - 1;
    int peer = bl >= 1 ? b[0] : 0;
    if (tag == 'M') {   /* a game message */
        if (bl < 4)
            return;
        qmsg *m = q_new(bl - 4);
        if (!m)
            return;
        m->from = PID(from);
        m->to = (uint32_t)(b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24);
        memcpy(m->data, b + 4, (size_t)(bl - 4));
        q_push(m);
        return;
    }
    if (tag == 'C') {   /* chat: u32 to (player or group), u16 text */
        if (bl < 4)
            return;
        int n = (bl - 4) / 2;
        qmsg *m = q_new((n + 1) * 2);
        if (!m)
            return;
        m->sys = 1;
        m->type = DPSYS_CHAT;
        m->id = PID(from);
        m->id2 = (uint32_t)(b[0] | b[1] << 8 | b[2] << 16 | (uint32_t)b[3] << 24);
        memcpy(m->data, b + 4, (size_t)n * 2);
        q_push(m);
        return;
    }
    if (S.host) {   /* requests from guests: only about themselves */
        if (tag == 'p') {
            int pid;
            if (get_player(b, bl, &pid) < 0 || pid != from)
                return;
            S.p[from].in_group = 0;
            q_sys(DPSYS_CREATEPLAYERORGROUP, 1, PID(from), 0, S.p[from].name, S.p[from].data, S.p[from].dlen);
            static uint8_t t[PDATA + 128];
            int o = put_player(t, from);
            send_tag(0, 'P', t, o);
        } else if (tag == 'a') {
            host_add_to_group(from);
        } else if (tag == 'x') {
            host_remove(from, 1);
        }
        return;
    }
    if (from != 1)
        return;
    /* the host's word */
    switch (tag) {
    case 'S': {
        if (bl < 4)
            return;
        int o = 0;
        S.group_on = b[o++];
        int gl = b[o++];
        if (gl >= NAMEW || o + gl * 2 + 2 > bl)
            return;
        memset(S.group_name, 0, sizeof S.group_name);
        memcpy(S.group_name, b + o, (size_t)gl * 2);
        o += gl * 2;
        S.group_dlen = b[o] | b[o + 1] << 8;
        o += 2;
        if (S.group_dlen > PDATA || o + S.group_dlen > bl)
            return;
        memcpy(S.group_data, b + o, (size_t)S.group_dlen);
        o += S.group_dlen;
        int order = 0;
        while (o < bl) {
            int pid, r = get_player(b + o, bl - o, &pid);
            if (r < 0)
                break;
            o += r;
            if (S.p[pid].in_group)
                S.p[pid].order = ++order;
            else   /* created but not in the group yet: the game hears of it as of a new player */
                q_sys(DPSYS_CREATEPLAYERORGROUP, 1, PID(pid), 0, S.p[pid].name, S.p[pid].data, S.p[pid].dlen);
        }
        S.order_next = order;
        S.ready = 1;
        break;
    }
    case 'P': {
        int pid;
        if (get_player(b, bl, &pid) < 0 || PID(pid) == S.me)
            return;
        S.p[pid].in_group = 0;
        q_sys(DPSYS_CREATEPLAYERORGROUP, 1, PID(pid), 0, S.p[pid].name, S.p[pid].data, S.p[pid].dlen);
        break;
    }
    case 'A':
        if (peer >= 1 && peer <= MAXP) {
            S.p[peer].on = 1;
            S.p[peer].in_group = 1;
            S.p[peer].order = ++S.order_next;
            q_sys(DPSYS_ADDPLAYERTOGROUP, 1, GROUP_ID, PID(peer), NULL, NULL, 0);
        }
        break;
    case 'D':
        if (peer >= 1 && peer <= MAXP) {
            S.p[peer].in_group = 0;
            q_sys(DPSYS_DELETEPLAYERFROMGROUP, 1, GROUP_ID, PID(peer), NULL, NULL, 0);
        }
        break;
    case 'X':
        if (peer >= 1 && peer <= MAXP) {
            q_sys(DPSYS_DESTROYPLAYERORGROUP, 1, PID(peer), 0, S.p[peer].name, NULL, 0);
            S.p[peer].on = 0;
        }
        break;
    case 'G':
        if (bl <= PDATA) {
            S.group_dlen = bl;
            memcpy(S.group_data, b, (size_t)bl);
            q_sys(DPSYS_SETPLAYERORGROUPDATA, 0, GROUP_ID, 0, NULL, b, bl);
        }
        break;
    case 'Y':
        S.group_on = 0;
        q_sys(DPSYS_DESTROYPLAYERORGROUP, 0, GROUP_ID, 0, S.group_name, NULL, 0);
        break;
    default: break;
    }
}

static void pump(void)
{
    if (!S.net)
        return;
    wr_net_event e;
    while (wr_net_poll(S.net, &e)) {
        switch (e.kind) {
        case WR_NET_EV_DATA: on_msg(e.peer, e.data, e.len); break;
        case WR_NET_EV_JOINED:
            if (S.host)
                host_snapshot(e.peer);
            break;
        case WR_NET_EV_LEFT:
            if (S.host)
                host_remove(e.peer, 1);
            else if (e.peer == 1 && S.ready) {
                S.closed_by_host = 1;
                q_sys(DPSYS_SESSIONLOST, 0, 0, 0, NULL, NULL, 0);
            }
            break;
        case WR_NET_EV_FAILED: {
            char why[96] = "";
            if (e.data && e.len > 0)
                SDL_strlcpy(why, (const char *)e.data, (size_t)(e.len < (int)sizeof why ? e.len : (int)sizeof why));
            wr_log("dplay: join failed (%s)", why);
            S.failed = 1;
            break;
        }
        default: break;
        }
    }
}

void wr_dplay_pump(void) { pump(); }

/* WR_DPLAY_STATS=1: every 2 s a line (receive calls / messages, sends, queue), and when no message came for 5 s
 * while the game keeps asking, the guest stack once ("GS" lines for tools/stackwalk.py) - finds a stuck lockstep */
static struct { uint32_t t, rcalls, rmsgs, sends, sbytes, last_msg; int dumped; } g_st;
static void stats(X86Ctx *ctx, int got)
{
    static int on = -1;
    if (on < 0)
        on = getenv("WR_DPLAY_STATS") != NULL;
    if (!on)
        return;
    uint32_t now = wr_time_ms();
    if (!g_st.t)
        g_st.t = g_st.last_msg = now;
    if (got > 0) {
        g_st.rmsgs++;
        g_st.last_msg = now;
        g_st.dumped = 0;
    }
    if (got >= 0)
        g_st.rcalls++;
    if (now - g_st.last_msg > 5000 && !g_st.dumped) {
        g_st.dumped = 1;
        wr_log("dplay: no message for 5 s (players %d), guest stack:", S.net ? wr_net_count(S.net) : 0);
        uint32_t esp = ctx->r_esp;
        for (int i = 0; i < 96; i++)
            wr_log("GS %08X %08X", esp + 4u * (uint32_t)i, wr_rd32(esp + 4u * (uint32_t)i));
    }
    if (now - g_st.t >= 2000) {
        int q = 0;
        for (qmsg *m = q_head; m; m = m->next)
            q++;
        wr_log("dplay: 2 s: receive %u calls %u msgs, send %u (%u bytes), queue %d, players %d", g_st.rcalls,
               g_st.rmsgs, g_st.sends, g_st.sbytes, q, S.net ? wr_net_count(S.net) : 0);
        g_st.t = now;
        g_st.rcalls = g_st.rmsgs = g_st.sends = g_st.sbytes = 0;
    }
}

static void session_reset(void)
{
    if (S.net && S.host)
        wr_net_nat_stop();   /* the router mapping goes again */
    if (S.net)
        wr_net_close(S.net);
    q_clear();
    memset(&S, 0, sizeof S);
}

/* ---- sessions (EnumSessions) ------------------------------------------------------------------------------- */

#define SESS_MAX 16
static struct { wr_net_lan_entry e; uint32_t key; } g_sess[SESS_MAX];
static int g_nsess;
static int g_lan_on;

static uint32_t addr_key(const char *a)
{
    uint32_t h = 2166136261u;
    for (; *a; a++)
        h = (h ^ (uint8_t)*a) * 16777619u;
    return h | 1u;
}

static void sess_refresh(void)
{
    if (!g_lan_on) {
        wr_net_lan_start();
        g_lan_on = 1;
    }
    char want[64] = "";
    if (g_target[0]) {   /* one host: only that one is listed ("a.b.c.d:port" as the LAN list writes it) */
        wr_net_lan_add(g_target);
        if (!wr_net_code_parse(g_target, want, sizeof want))
            SDL_snprintf(want, sizeof want, strchr(g_target, ':') ? "%s" : "%s:27820", g_target);
    }
    wr_net_lan_entry e[SESS_MAX];
    int n = wr_net_lan_list(e, SESS_MAX);
    g_nsess = 0;
    for (int i = 0; i < n; i++) {
        if (e[i].build != g_build)
            continue;   /* another version: not listed (the join would be refused) */
        if (want[0] && strcmp(e[i].addr, want))
            continue;
        g_sess[g_nsess].e = e[i];
        g_sess[g_nsess].key = addr_key(e[i].addr);
        g_nsess++;
    }
}

/* a DPSESSIONDESC2 (0x50) in guest memory for session i */
static void sess_desc(uint32_t d, uint32_t name_va, int i)
{
    for (uint32_t k = 0; k < 0x50; k += 4)
        wr_wr32(d + k, 0);
    wr_wr32(d + 0x00, 0x50);
    wr_wr32(d + 0x04, 0x8000u | (g_sess[i].e.started ? DPSESSION_JOINDISABLED : 0));
    wr_wr32(d + 0x08, g_sess[i].key);   /* guidInstance: our key */
    wr_wr32(d + 0x0C, 0x47324E54);      /* "TN2G" */
    wr_wr32(d + 0x28, (uint32_t)g_sess[i].e.max_players);
    wr_wr32(d + 0x2C, (uint32_t)g_sess[i].e.players);
    const char *nm = g_sess[i].e.name;
    int k = 0;
    for (; nm[k] && k < NAMEW - 1; k++)
        wr_wr16(name_va + 2u * (uint32_t)k, (uint8_t)nm[k]);
    wr_wr16(name_va + 2u * (uint32_t)k, 0);
    wr_wr32(d + 0x30, name_va);
}

/* ---- IDirectPlay3W ----------------------------------------------------------------------------------------- */

WR_HANDLER(dp_QueryInterface)
{
    (void)base;
    uint32_t o = WR_ARG(0), ppv = WR_ARG(2);
    if (ppv)
        wr_wr32(ppv, o);
    wr_wr32(o + 4, wr_rd32(o + 4) + 1);
    WR_RET(DP_OK, 3);
}
WR_HANDLER(dp_AddRef) { (void)base; uint32_t o = WR_ARG(0); wr_wr32(o + 4, wr_rd32(o + 4) + 1); WR_RET(wr_rd32(o + 4), 1); }
WR_HANDLER(dp_Release) { (void)base; uint32_t o = WR_ARG(0), r = wr_rd32(o + 4); if (r) r--; wr_wr32(o + 4, r); WR_RET(r, 1); }

static int peer_of(uint32_t id) { return id > 0x100 && id <= 0x100 + MAXP ? (int)(id - 0x100) : 0; }

WR_HANDLER(dp_AddPlayerToGroup)
{
    (void)base;
    uint32_t g = WR_ARG(1), id = WR_ARG(2);
    int peer = peer_of(id);
    if (g != GROUP_ID || !S.net)
        WR_RET(DPERR_INVALIDGROUP, 3);
    if (!peer || !S.p[peer].on)
        WR_RET(DPERR_INVALIDPLAYER, 3);
    if (S.host) {
        host_add_to_group(peer);
    } else {
        send_tag(1, 'a', NULL, 0);   /* a guest adds only itself; the host tells everyone in its order */
    }
    WR_RET(DP_OK, 3);
}

WR_HANDLER(dp_Close)
{
    (void)base;
    if (S.net) {
        uint32_t end = wr_time_ms() + 250;   /* let the last reliable messages (quit, destroy) go out */
        while ((int32_t)(wr_time_ms() - end) < 0) {
            pump();
            SDL_Delay(5);
        }
        wr_log("dplay: session closed");
    }
    session_reset();
    WR_RET(DP_OK, 1);
}

WR_HANDLER(dp_CreateGroup)
{
    (void)base;
    uint32_t out = WR_ARG(1), name = WR_ARG(2), data = WR_ARG(3), size = WR_ARG(4);
    if (!S.net || !S.host)
        WR_RET(DPERR_UNSUPPORTED, 6);
    S.group_on = 1;
    w_from_guest(name ? wr_rd32(name + 8) : 0, S.group_name);
    S.group_dlen = size > PDATA ? PDATA : (int)size;
    if (data && S.group_dlen)
        memcpy(S.group_data, wr_ptr(data), (size_t)S.group_dlen);
    if (out)
        wr_wr32(out, GROUP_ID);
    WR_RET(DP_OK, 6);
}

WR_HANDLER(dp_CreatePlayer)
{
    (void)base;
    uint32_t out = WR_ARG(1), name = WR_ARG(2), data = WR_ARG(4), size = WR_ARG(5);
    if (!S.net)
        WR_RET(DPERR_NOCONNECTION, 7);
    int self = wr_net_self(S.net);
    dp_player *p = &S.p[self];
    memset(p, 0, sizeof *p);
    p->on = 1;
    w_from_guest(name ? wr_rd32(name + 8) : 0, p->name);
    p->dlen = size > PDATA ? PDATA : (int)size;
    if (data && p->dlen)
        memcpy(p->data, wr_ptr(data), (size_t)p->dlen);
    S.me = PID(self);
    if (out)
        wr_wr32(out, S.me);
    char nm[NAMEW];
    w_to_utf8(p->name, nm, sizeof nm);
    wr_log("dplay: player %u '%s' created", S.me, nm);
    if (S.host) {
        static uint8_t t[PDATA + 128];
        int o = put_player(t, self);
        send_tag(0, 'P', t, o);
    } else {
        static uint8_t t[PDATA + 128];
        int o = put_player(t, self);
        send_tag(1, 'p', t, o);
    }
    WR_RET(DP_OK, 7);
}

WR_HANDLER(dp_DeletePlayerFromGroup)
{
    (void)base;
    uint32_t id = WR_ARG(2);
    int peer = peer_of(id);
    if (!S.net || !peer)
        WR_RET(DPERR_INVALIDPLAYER, 3);
    if (S.host) {
        host_remove(peer, 0);
        if (peer != 1)
            wr_net_kick(S.net, peer);   /* removed from the game's group = out of the session (a kick) */
    }
    WR_RET(DP_OK, 3);
}

WR_HANDLER(dp_DestroyGroup)
{
    (void)base;
    if (S.net && S.host && S.group_on) {
        S.group_on = 0;
        send_tag(0, 'Y', NULL, 0);
    }
    WR_RET(DP_OK, 2);
}

WR_HANDLER(dp_DestroyPlayer)
{
    (void)base;
    uint32_t id = WR_ARG(1);
    int peer = peer_of(id);
    if (S.net && peer && PID(peer) == S.me) {
        if (S.host)
            host_remove(peer, 1);
        else
            send_tag(1, 'x', NULL, 0);
        S.me = 0;
    }
    WR_RET(DP_OK, 2);
}

/* a DPNAME (0x10) with the short name, in guest memory */
static void put_dpname(uint32_t dn, uint32_t str, const uint16_t *w)
{
    int n = wlen(w);
    for (int i = 0; i < n; i++)
        wr_wr16(str + 2u * (uint32_t)i, w[i]);
    wr_wr16(str + 2u * (uint32_t)n, 0);
    wr_wr32(dn + 0, 0x10);
    wr_wr32(dn + 4, 0);
    wr_wr32(dn + 8, str);
    wr_wr32(dn + 12, 0);
}

/* EnumPlayersCallback2(DPID, DWORD type, LPCDPNAME, DWORD flags, LPVOID ctx) */
static int enum_cb(X86Ctx *ctx, uint32_t cb, uint32_t id, uint32_t type, const uint16_t *name, uint32_t uctx)
{
    uint32_t tmp = wr_heap_alloc(0x10 + NAMEW * 2, 1);
    put_dpname(tmp, tmp + 0x10, name);
    uint32_t args[5] = { id, type, tmp, 0, uctx };
    uint32_t r = wr_call_guest(ctx, cb, 5, args);
    wr_heap_free(tmp);
    return r != 0;
}

WR_HANDLER(dp_EnumGroupPlayers)
{
    (void)base;
    uint32_t g = WR_ARG(1), cb = WR_ARG(3), uctx = WR_ARG(4);
    pump();
    if (g != GROUP_ID || !S.group_on)
        WR_RET(DPERR_INVALIDGROUP, 6);
    int done[MAXP + 1] = { 0 };
    for (;;) {
        int best = 0;
        for (int i = 1; i <= MAXP; i++)
            if (S.p[i].on && S.p[i].in_group && !done[i] && (!best || S.p[i].order < S.p[best].order))
                best = i;
        if (!best)
            break;
        done[best] = 1;
        if (!enum_cb(ctx, cb, PID(best), 1, S.p[best].name, uctx))
            break;
    }
    WR_RET(DP_OK, 6);
}

WR_HANDLER(dp_EnumGroups)
{
    (void)base;
    uint32_t cb = WR_ARG(2), uctx = WR_ARG(3);
    pump();
    if (S.group_on)
        enum_cb(ctx, cb, GROUP_ID, 0, S.group_name, uctx);
    WR_RET(DP_OK, 5);
}

WR_HANDLER(dp_EnumPlayers)
{
    (void)base;
    uint32_t cb = WR_ARG(2), uctx = WR_ARG(3);
    pump();
    for (int i = 1; i <= MAXP; i++)
        if (S.p[i].on && !enum_cb(ctx, cb, PID(i), 1, S.p[i].name, uctx))
            break;
    WR_RET(DP_OK, 5);
}

/* EnumSessionsCallback2(LPCDPSESSIONDESC2, LPDWORD timeout, DWORD flags, LPVOID ctx) */
WR_HANDLER(dp_EnumSessions)
{
    (void)base;
    uint32_t cb = WR_ARG(3), uctx = WR_ARG(4), flags = WR_ARG(5);
    sess_refresh();
    /* one descriptor + name per list place, kept for good: the game keeps the name pointers of its copies */
    static uint32_t s_desc[SESS_MAX], s_to;
    if (!s_to)
        s_to = wr_galloc(4);
    wr_wr32(s_to, 1000);
    for (int i = 0; i < g_nsess; i++) {
        if (!s_desc[i])
            s_desc[i] = wr_galloc(0x50 + NAMEW * 2);
        sess_desc(s_desc[i], s_desc[i] + 0x50, i);
        uint32_t args[4] = { s_desc[i], s_to, 0, uctx };
        if (!wr_call_guest(ctx, cb, 4, args))
            break;
    }
    if (!(flags & DPENUMSESSIONS_ASYNC)) {
        uint32_t args[4] = { 0, s_to, DPESC_TIMEDOUT, uctx };
        wr_call_guest(ctx, cb, 4, args);
    }
    WR_RET(DP_OK, 6);
}

WR_HANDLER(dp_GetCaps)
{
    (void)base;
    uint32_t c = WR_ARG(1);
    if (c) {
        uint32_t sz = wr_rd32(c);
        for (uint32_t k = 4; k < sz && k < 0x28; k += 4)
            wr_wr32(c + k, 0);
        if (sz >= 0x10)
            wr_wr32(c + 8, (uint32_t)MAXP);
        if (sz >= 0x18)
            wr_wr32(c + 0x14, 1200);
    }
    WR_RET(DP_OK, 3);
}

static uint32_t give_data(uint32_t data, uint32_t psize, const void *src, int len)
{
    if (!psize)
        return DPERR_INVALIDPARAMS;
    uint32_t have = wr_rd32(psize);
    wr_wr32(psize, (uint32_t)len);
    if (!data || have < (uint32_t)len)
        return DPERR_BUFFERTOOSMALL;
    if (len)
        memcpy(wr_ptr(data), src, (size_t)len);
    return DP_OK;
}

WR_HANDLER(dp_GetGroupData)
{
    (void)base;
    pump();
    if (WR_ARG(1) != GROUP_ID || !S.group_on)
        WR_RET(DPERR_INVALIDGROUP, 5);
    WR_RET(give_data(WR_ARG(2), WR_ARG(3), S.group_data, S.group_dlen), 5);
}

WR_HANDLER(dp_GetPlayerData)
{
    (void)base;
    int peer = peer_of(WR_ARG(1));
    if (!peer || !S.p[peer].on)
        WR_RET(DPERR_INVALIDPLAYER, 5);
    WR_RET(give_data(WR_ARG(2), WR_ARG(3), S.p[peer].data, S.p[peer].dlen), 5);
}

WR_HANDLER(dp_GetMessageCount)
{
    (void)base;
    pump();
    uint32_t n = 0;
    for (qmsg *m = q_head; m; m = m->next)
        n++;
    if (WR_ARG(2))
        wr_wr32(WR_ARG(2), n);
    WR_RET(DP_OK, 3);
}

WR_HANDLER(dp_Open)
{
    (void)base;
    uint32_t d = WR_ARG(1), flags = WR_ARG(2);
    if (!d)
        WR_RET(DPERR_INVALIDPARAMS, 3);
    session_reset();
    if (flags & DPOPEN_CREATE) {
        uint16_t w[NAMEW];
        w_from_guest(wr_rd32(d + 0x30), w);
        w_to_utf8(w, S.sess_name, sizeof S.sess_name);
        S.max_players = (int)wr_rd32(d + 0x28);
        if (S.max_players < 2 || S.max_players > MAXP)
            S.max_players = MAXP;
        S.net = wr_net_host(0, S.sess_name, g_build, S.max_players, NULL, 0);
        if (!S.net)
            WR_RET(DPERR_GENERIC, 3);
        S.host = 1;
        S.ready = 1;
        wr_net_nat_start(wr_net_port(S.net));
        WR_RET(DP_OK, 3);
    }
    /* join: the session from the last EnumSessions */
    uint32_t key = wr_rd32(d + 0x08);
    const char *addr = NULL;
    for (int i = 0; i < g_nsess; i++)
        if (g_sess[i].key == key)
            addr = g_sess[i].e.addr;
    if (!addr)
        WR_RET(DPERR_GENERIC, 3);
    char name[WR_NET_NAME];
    SDL_strlcpy(name, "player", sizeof name);
    S.net = wr_net_join(addr, name, g_build);
    if (!S.net)
        WR_RET(DPERR_GENERIC, 3);
    uint32_t end = wr_time_ms() + 7000;
    while (!S.ready && !S.failed && (int32_t)(wr_time_ms() - end) < 0) {
        pump();
        SDL_Delay(5);
    }
    if (!S.ready) {
        wr_log("dplay: could not join %s", addr);
        session_reset();
        WR_RET(DPERR_GENERIC, 3);
    }
    wr_log("dplay: joined %s as player %d", addr, wr_net_self(S.net));
    WR_RET(DP_OK, 3);
}

/* Receive(this, LPDPID from, LPDPID to, DWORD flags, LPVOID data, LPDWORD size) */
WR_HANDLER(dp_Receive)
{
    (void)base;
    uint32_t pfrom = WR_ARG(1), pto = WR_ARG(2), data = WR_ARG(4), psize = WR_ARG(5);
    pump();
    qmsg *m = q_head;
    stats(ctx, m != NULL);
    static uint32_t empty;   /* the game waits for the others' input by asking again at once (a busy loop) */
    if (!m) {
        if (++empty >= 32)
            wr_sleep_ns(250000ull);   /* 0.25 ms: 4000 looks a second instead of ~750000 */
        WR_RET(DPERR_NOMESSAGES, 6);
    }
    empty = 0;
    if (!psize)
        WR_RET(DPERR_INVALIDPARAMS, 6);
    uint32_t need;
    if (!m->sys)
        need = (uint32_t)m->len;
    else
        switch (m->type) {
        case DPSYS_CREATEPLAYERORGROUP: need = 0x30 + (uint32_t)m->len + NAMEW * 2; break;
        case DPSYS_DESTROYPLAYERORGROUP: need = 0x34 + NAMEW * 2; break;
        case DPSYS_SETPLAYERORGROUPDATA: need = 0x14 + (uint32_t)m->len; break;
        case DPSYS_CHAT: need = 0x18 + 0x0C + (uint32_t)m->len; break;
        case DPSYS_SESSIONLOST: need = 4; break;
        default: need = 12; break;
        }
    uint32_t have = wr_rd32(psize);
    wr_wr32(psize, need);
    if (!data || have < need)
        WR_RET(DPERR_BUFFERTOOSMALL, 6);
    q_head = m->next;
    if (!q_head)
        q_tail = NULL;
    if (!m->sys) {
        if (pfrom)
            wr_wr32(pfrom, m->from);
        if (pto)
            wr_wr32(pto, S.me);
        memcpy(wr_ptr(data), m->data, (size_t)m->len);
        free(m);
        WR_RET(DP_OK, 6);
    }
    if (pfrom)
        wr_wr32(pfrom, 0);   /* DPID_SYSMSG */
    if (pto)
        wr_wr32(pto, S.me);
    for (uint32_t k = 0; k < need; k += 4)
        wr_wr32(data + k, 0);
    wr_wr32(data, m->type);
    switch (m->type) {
    case DPSYS_CREATEPLAYERORGROUP: {
        uint32_t dv = data + 0x30, sv = dv + (((uint32_t)m->len + 3u) & ~3u);
        wr_wr32(data + 0x04, (uint32_t)m->ptype);
        wr_wr32(data + 0x08, m->id);
        wr_wr32(data + 0x0C, (uint32_t)wr_dplay_session_count());
        wr_wr32(data + 0x10, m->len ? dv : 0);
        wr_wr32(data + 0x14, (uint32_t)m->len);
        if (m->len)
            memcpy(wr_ptr(dv), m->data, (size_t)m->len);
        if (sv + NAMEW * 2 > data + need)   /* the rounding above may need 3 more bytes */
            sv = dv + (uint32_t)m->len;
        put_dpname(data + 0x18, sv, m->name);
        break;
    }
    case DPSYS_DESTROYPLAYERORGROUP:
        wr_wr32(data + 0x04, (uint32_t)m->ptype);
        wr_wr32(data + 0x08, m->id);
        put_dpname(data + 0x1C, data + 0x34, m->name);
        break;
    case DPSYS_ADDPLAYERTOGROUP:
    case DPSYS_DELETEPLAYERFROMGROUP:
        wr_wr32(data + 0x04, m->id);
        wr_wr32(data + 0x08, m->id2);
        break;
    case DPSYS_SETPLAYERORGROUPDATA:
        wr_wr32(data + 0x04, (uint32_t)m->ptype);
        wr_wr32(data + 0x08, m->id);
        wr_wr32(data + 0x0C, data + 0x14);
        wr_wr32(data + 0x10, (uint32_t)m->len);
        memcpy(wr_ptr(data + 0x14), m->data, (size_t)m->len);
        break;
    case DPSYS_CHAT: {
        uint32_t chat = data + 0x18;
        wr_wr32(data + 0x08, m->id);
        wr_wr32(data + 0x0C, m->id2 == GROUP_ID ? 0 : m->id2);
        wr_wr32(data + 0x10, m->id2 == GROUP_ID ? GROUP_ID : 0);
        wr_wr32(data + 0x14, chat);
        wr_wr32(chat + 0, 0x0C);
        wr_wr32(chat + 4, 0);
        wr_wr32(chat + 8, chat + 0x0C);
        memcpy(wr_ptr(chat + 0x0C), m->data, (size_t)m->len);
        break;
    }
    default: break;
    }
    free(m);
    WR_RET(DP_OK, 6);
}

/* Send(this, from, to, flags, data, size) */
WR_HANDLER(dp_Send)
{
    (void)base;
    uint32_t to = WR_ARG(2), flags = WR_ARG(3), data = WR_ARG(4), size = WR_ARG(5);
    if (!S.net || size > WR_NET_MAX_MSG - 8)
        WR_RET(DPERR_INVALIDPARAMS, 6);
    int peer = to == 0 || to == GROUP_ID ? 0 : peer_of(to);
    if (to && to != GROUP_ID && !peer)
        WR_RET(DPERR_INVALIDPLAYER, 6);
    uint8_t stackbuf[256], *b = size + 5 <= sizeof stackbuf ? stackbuf : malloc(size + 5);
    if (!b)
        WR_RET(DPERR_GENERIC, 6);
    b[0] = 'M';
    b[1] = (uint8_t)to, b[2] = (uint8_t)(to >> 8), b[3] = (uint8_t)(to >> 16), b[4] = (uint8_t)(to >> 24);
    if (size)
        memcpy(b + 5, wr_ptr(data), size);
    int ok = wr_net_send(S.net, peer, b, (int)size + 5, (flags & DPSEND_GUARANTEED) != 0);
    g_st.sends++;
    g_st.sbytes += size;
    stats(ctx, -1);
    if (b != stackbuf)
        free(b);
    pump();
    WR_RET(ok || wr_net_count(S.net) <= 1 ? DP_OK : DPERR_INVALIDPLAYER, 6);
}

WR_HANDLER(dp_SetGroupData)
{
    (void)base;
    uint32_t data = WR_ARG(2), size = WR_ARG(3);
    if (WR_ARG(1) != GROUP_ID || !S.net)
        WR_RET(DPERR_INVALIDGROUP, 5);
    if (!S.host)
        WR_RET(DPERR_UNSUPPORTED, 5);
    S.group_dlen = size > PDATA ? PDATA : (int)size;
    if (S.group_dlen)
        memcpy(S.group_data, wr_ptr(data), (size_t)S.group_dlen);
    send_tag(0, 'G', S.group_data, S.group_dlen);
    WR_RET(DP_OK, 5);
}

WR_HANDLER(dp_SetSessionDesc)
{
    (void)base;
    uint32_t d = WR_ARG(1);
    if (S.net && S.host && d)
        wr_net_set_started(S.net, (wr_rd32(d + 4) & DPSESSION_JOINDISABLED) != 0);
    WR_RET(DP_OK, 3);
}

/* EnumConnections(this, guidApp, cb, ctx, flags): one, TCP/IP.
 * EnumConnectionsCallback(LPCGUID sp, LPVOID conn, DWORD size, LPCDPNAME name, DWORD flags, LPVOID ctx) */
static const uint8_t k_sp_tcpip[16] = { 0xE0, 0x5E, 0xE9, 0x36, 0x77, 0x85, 0xCF, 0x11, 0x96, 0x0C, 0x00, 0x80, 0xC7, 0x53, 0x4E, 0x82 };
WR_HANDLER(dp_EnumConnections)
{
    (void)base;
    uint32_t cb = WR_ARG(2), uctx = WR_ARG(3);
    static const uint16_t nm[] = { 'I','n','t','e','r','n','e','t',' ','T','C','P','/','I','P',' ','C','o','n','n','e','c','t','i','o','n',0 };
    /* kept for good (the game may keep the pointers it is shown); two copies: TCP/IP, IPX */
    uint32_t mem = wr_galloc(16 + 40 + 0x10 + sizeof nm);
    memcpy(wr_ptr(mem), k_sp_tcpip, 16);
    uint32_t conn = mem + 16;   /* an address: {DPAID_ServiceProvider, 16, sp guid} */
    static const uint8_t k_aid_sp[16] = { 0xC0, 0x6C, 0xB1, 0x07, 0x0F, 0x7C, 0xCF, 0x11, 0x9C, 0x4E, 0x00, 0xA0, 0xC9, 0x05, 0x42, 0x5E };
    memcpy(wr_ptr(conn), k_aid_sp, 16);
    wr_wr32(conn + 16, 16);
    memcpy(wr_ptr(conn + 20), k_sp_tcpip, 16);
    uint32_t dn = conn + 40, str = dn + 0x10;
    memcpy(wr_ptr(str), nm, sizeof nm);
    wr_wr32(dn + 0, 0x10);
    wr_wr32(dn + 4, 0);
    wr_wr32(dn + 8, str);
    wr_wr32(dn + 12, 0);
    uint32_t args[6] = { mem, conn, 36, dn, 0, uctx };
    wr_call_guest(ctx, cb, 6, args);
    /* the same connection once more as IPX: a game without a saved choice looks for IPX first (GTA 2 does) */
    static const uint8_t k_sp_ipx[16] = { 0x00, 0xC4, 0x5B, 0x68, 0x2C, 0x9D, 0xCF, 0x11, 0xA9, 0xCD, 0x00, 0xAA, 0x00, 0x68, 0x86, 0xE3 };
    uint32_t m2 = wr_galloc(16 + 40);
    memcpy(wr_ptr(m2), k_sp_ipx, 16);
    memcpy(wr_ptr(m2 + 16), wr_ptr(conn), 20);
    memcpy(wr_ptr(m2 + 36), k_sp_ipx, 16);
    uint32_t args2[6] = { m2, m2 + 16, 36, dn, 0, uctx };
    wr_call_guest(ctx, cb, 6, args2);
    WR_RET(DP_OK, 5);
}

/* InitializeConnection(this, address, flags): our compound address - a host name in it means "that host" */
WR_HANDLER(dp_InitializeConnection)
{
    (void)base;
    uint32_t a = WR_ARG(1);
    /* elements: guid[16], u32 size, data[size] (as CreateCompoundAddress below writes them) */
    if (a && wr_rd32(a) == 0x4D4F4357u) {   /* "WCOM" = ours */
        uint32_t total = wr_rd32(a + 4), o = 8;
        while (o + 20 <= total) {
            uint32_t sz = wr_rd32(a + o + 16);
            if (sz >= 2 && sz <= 256 && !(sz & 1) && sz != 16) {   /* a wide string: the host */
                uint16_t w[NAMEW];
                w_from_guest(a + o + 20, w);
                char h[64];
                w_to_utf8(w, h, sizeof h);
                SDL_strlcpy(g_target, h, sizeof g_target);
                wr_log("dplay: connection to '%s'", h[0] ? h : "(LAN)");
            }
            o += 20 + ((sz + 3u) & ~3u);
        }
    }
    WR_RET(DP_OK, 3);
}

/* SendChatMessage(this, from, to, flags, LPDPCHAT {size, flags, lpszMessage}) */
WR_HANDLER(dp_SendChatMessage)
{
    (void)base;
    uint32_t to = WR_ARG(2), chat = WR_ARG(4);
    if (!S.net || !chat)
        WR_RET(DPERR_INVALIDPARAMS, 5);
    uint32_t s = wr_rd32(chat + 8);
    uint8_t b[4 + 256 * 2];
    b[0] = (uint8_t)to, b[1] = (uint8_t)(to >> 8), b[2] = (uint8_t)(to >> 16), b[3] = (uint8_t)(to >> 24);
    int n = 0;
    for (; s && n < 255; n++) {
        uint16_t c = wr_rd16(s + 2u * (uint32_t)n);
        if (!c)
            break;
        b[4 + 2 * n] = (uint8_t)c;
        b[5 + 2 * n] = (uint8_t)(c >> 8);
    }
    int peer = to == GROUP_ID || to == 0 ? 0 : peer_of(to);
    send_tag(peer, 'C', b, 4 + 2 * n);
    WR_RET(DP_OK, 5);
}

WR_HANDLER(dp_ok2) { (void)base; WR_RET(DP_OK, 2); }
WR_HANDLER(dp_ok4) { (void)base; WR_RET(DP_OK, 4); }
WR_HANDLER(dp_ok5) { (void)base; WR_RET(DP_OK, 5); }
WR_HANDLER(dp_ns2) { (void)base; WR_RET(DPERR_UNSUPPORTED, 2); }
WR_HANDLER(dp_ns3) { (void)base; WR_RET(DPERR_UNSUPPORTED, 3); }
WR_HANDLER(dp_ns4) { (void)base; WR_RET(DPERR_UNSUPPORTED, 4); }
WR_HANDLER(dp_ns5) { (void)base; WR_RET(DPERR_UNSUPPORTED, 5); }
WR_HANDLER(dp_ns6) { (void)base; WR_RET(DPERR_UNSUPPORTED, 6); }

/* IDirectPlay3W vtable order (IUnknown, IDirectPlay2, IDirectPlay3) */
static const wr_handler_t k_dp_fns[] = {
    dp_QueryInterface, dp_AddRef, dp_Release,
    dp_AddPlayerToGroup,      /* 0x0C */
    dp_Close,                 /* 0x10 */
    dp_CreateGroup,           /* 0x14 */
    dp_CreatePlayer,          /* 0x18 */
    dp_DeletePlayerFromGroup, /* 0x1C */
    dp_DestroyGroup,          /* 0x20 */
    dp_DestroyPlayer,         /* 0x24 */
    dp_EnumGroupPlayers,      /* 0x28 */
    dp_EnumGroups,            /* 0x2C */
    dp_EnumPlayers,           /* 0x30 */
    dp_EnumSessions,          /* 0x34 */
    dp_GetCaps,               /* 0x38 */
    dp_GetGroupData,          /* 0x3C */
    dp_ns4,                   /* 0x40 GetGroupName */
    dp_GetMessageCount,       /* 0x44 */
    dp_ns4,                   /* 0x48 GetPlayerAddress */
    dp_ns4,                   /* 0x4C GetPlayerCaps */
    dp_GetPlayerData,         /* 0x50 */
    dp_ns4,                   /* 0x54 GetPlayerName */
    dp_ns3,                   /* 0x58 GetSessionDesc */
    dp_ok2,                   /* 0x5C Initialize */
    dp_Open,                  /* 0x60 */
    dp_Receive,               /* 0x64 */
    dp_Send,                  /* 0x68 */
    dp_SetGroupData,          /* 0x6C */
    dp_ok4,                   /* 0x70 SetGroupName */
    dp_ok5,                   /* 0x74 SetPlayerData */
    dp_ok4,                   /* 0x78 SetPlayerName */
    dp_SetSessionDesc,        /* 0x7C */
    dp_ns4,                   /* 0x80 AddGroupToGroup */
    dp_ns6,                   /* 0x84 CreateGroupInGroup */
    dp_ns3,                   /* 0x88 DeleteGroupFromGroup */
    dp_EnumConnections,       /* 0x8C */
    dp_ns6,                   /* 0x90 EnumGroupsInGroup */
    dp_ns5,                   /* 0x94 GetGroupConnectionSettings */
    dp_InitializeConnection,  /* 0x98 */
    dp_ns5,                   /* 0x9C SecureOpen */
    dp_SendChatMessage,       /* 0xA0 */
    dp_ns4,                   /* 0xA4 SetGroupConnectionSettings */
    dp_ns2,                   /* 0xA8 StartSession */
    dp_ns3,                   /* 0xAC GetGroupFlags */
    dp_ns3,                   /* 0xB0 GetGroupParent */
    dp_ns5,                   /* 0xB4 GetPlayerAccount */
    dp_ns3,                   /* 0xB8 GetPlayerFlags */
};

/* ---- IDirectPlayLobby2W: only CreateCompoundAddress ------------------------------------------------------- */

/* CreateCompoundAddress(this, LPCDPCOMPOUNDADDRESSELEMENT elems {guid, size, data} x n, n, out, LPDWORD size) */
WR_HANDLER(lb_CreateCompoundAddress)
{
    (void)base;
    uint32_t el = WR_ARG(1), n = WR_ARG(2), out = WR_ARG(3), psize = WR_ARG(4);
    uint32_t need = 8;
    for (uint32_t i = 0; i < n; i++)
        need += 20 + ((wr_rd32(el + 24 * i + 16) + 3u) & ~3u);
    if (!psize)
        WR_RET(DPERR_INVALIDPARAMS, 5);
    uint32_t have = wr_rd32(psize);
    wr_wr32(psize, need);
    if (!out || have < need)
        WR_RET(DPERR_BUFFERTOOSMALL, 5);
    wr_wr32(out, 0x4D4F4357u);
    wr_wr32(out + 4, need);
    uint32_t o = 8;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = el + 24 * i, sz = wr_rd32(e + 16), d = wr_rd32(e + 20);
        memcpy(wr_ptr(out + o), wr_ptr(e), 16);
        wr_wr32(out + o + 16, sz);
        if (sz && d)
            memcpy(wr_ptr(out + o + 20), wr_ptr(d), sz);
        o += 20 + ((sz + 3u) & ~3u);
    }
    WR_RET(DP_OK, 5);
}

static const wr_handler_t k_lb_fns[] = {
    dp_QueryInterface, dp_AddRef, dp_Release,
    dp_ns5,   /* 0x0C Connect */
    dp_ns6,   /* 0x10 CreateAddress */
    dp_ok5,   /* 0x14 EnumAddress (modems only: none) */
    dp_ok5,   /* 0x18 EnumAddressTypes */
    dp_ok4,   /* 0x1C EnumLocalApplications */
    dp_ns4,   /* 0x20 GetConnectionSettings */
    dp_ns6,   /* 0x24 ReceiveLobbyMessage */
    dp_ns5,   /* 0x28 RunApplication */
    dp_ns5,   /* 0x2C SendLobbyMessage */
    dp_ns4,   /* 0x30 SetConnectionSettings */
    dp_ns4,   /* 0x34 SetLobbyMessageEvent */
    lb_CreateCompoundAddress,   /* 0x38 */
};

static uint32_t make_obj(const wr_handler_t *fns, int n, const char *what)
{
    uint32_t v = wr_galloc(4u * (uint32_t)n);
    for (int i = 0; i < n; i++) {
        char lbl[64];
        SDL_snprintf(lbl, sizeof lbl, "%s+0x%02X", what, (unsigned)(i * 4));
        wr_wr32(v + 4u * (uint32_t)i, wr_thunk_for(fns[i], SDL_strdup(lbl)));   /* labels live for good */
    }
    uint32_t o = wr_galloc(16);
    wr_wr32(o, v);
    wr_wr32(o + 4, 1);
    return o;
}

/* the objects (one each; the game makes them once) */
uint32_t wr_dplay_object(void)
{
    if (!g_dp_obj)
        g_dp_obj = make_obj(k_dp_fns, (int)(sizeof k_dp_fns / sizeof k_dp_fns[0]), "IDirectPlay3W");
    return g_dp_obj;
}

uint32_t wr_dplay_lobby_object(void)
{
    if (!g_lobby_obj)
        g_lobby_obj = make_obj(k_lb_fns, (int)(sizeof k_lb_fns / sizeof k_lb_fns[0]), "IDirectPlayLobby2W");
    return g_lobby_obj;
}
