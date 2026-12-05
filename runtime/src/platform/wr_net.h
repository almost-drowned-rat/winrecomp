/*
 * winrecomp runtime - network play over UDP (GTA 2 M9.2, 2026-12-05).
 *
 * One session = a host and up to WR_NET_MAX_PEERS - 1 guests. Star: every guest talks only to the host, the host
 * passes messages between guests on (only the host needs to be reachable - one port, opened by UPnP or by hand).
 * Peer ids: 1 = the host, 2.. guests in join order; 0 as a target = everyone else.
 *
 * Messages are reliable and in order (resent until acknowledged, any size up to WR_NET_MAX_MSG) or unreliable
 * (one datagram, may be lost or come twice). A peer that is silent for WR_NET_TIMEOUT_MS is dropped: everyone gets
 * a LEFT event - never a frozen game.
 *
 * LAN: hosts answer a broadcast; wr_net_lan_* lists them. Internet: a join code (the host's address in 11
 * letters, e.g. "K4Q7M-2ZD9P-1"), see wr_net_code_*.
 *
 * Tests: WR_NET_SIM_LOSS (percent of datagrams dropped) and WR_NET_SIM_LAG (ms added, +-25 % jitter) on sending.
 * Everything is called from one thread (the game's); nothing blocks.
 */
#ifndef WR_NET_H
#define WR_NET_H

#include <stddef.h>
#include <stdint.h>

#define WR_NET_MAX_PEERS 16       /* ids 1..16; a game may allow fewer */
#define WR_NET_PORT 27820         /* the default game port (UDP) */
#define WR_NET_MAX_MSG 65536      /* one reliable message */
#define WR_NET_TIMEOUT_MS 8000
#define WR_NET_NAME 32            /* player / session names, with the 0 */
#define WR_NET_VER 24             /* the version text HELLO / TELL carry after the name, with the 0 */
#define WR_NET_SDATA 512          /* the host's session data (game settings), passed to every guest */

typedef struct wr_net wr_net;

enum {
    WR_NET_EV_NONE,
    WR_NET_EV_CONNECTED,   /* we are in: wr_net_self() is our id; .data = the session data */
    WR_NET_EV_FAILED,      /* join refused / no answer: .reason, .data = text */
    WR_NET_EV_JOINED,      /* .peer came in (also each peer already there, after CONNECTED) */
    WR_NET_EV_LEFT,        /* .peer left or timed out (.reason); the host leaving ends the session for guests */
    WR_NET_EV_DATA,        /* a message from .peer */
    WR_NET_EV_SDATA,       /* the host changed the session data (.data) */
};
enum { WR_NET_LEFT_BYE, WR_NET_LEFT_TIMEOUT, WR_NET_LEFT_KICKED, WR_NET_LEFT_HOST_GONE };
enum { WR_NET_FAIL_TIMEOUT, WR_NET_FAIL_FULL, WR_NET_FAIL_VERSION, WR_NET_FAIL_STARTED, WR_NET_FAIL_ADDRESS };

typedef struct {
    int kind, peer, reason;
    const uint8_t *data;   /* valid until the next wr_net_poll */
    int len;
} wr_net_event;

typedef struct {
    char addr[48];          /* "192.168.1.20:27820" */
    char name[WR_NET_NAME];
    int players, max_players, started;
    uint32_t build;         /* the game's network version (only equal ones play together) */
    char ver[WR_NET_VER];   /* the host's version text ("v1.2.3"), "" from an older host */
    uint32_t age_ms;        /* since its last answer */
} wr_net_lan_entry;

/* a session: host (port 0 = WR_NET_PORT, else the next free of WR_NET_PORT..+7) or join ("host:port" or a code) */
wr_net *wr_net_host(uint16_t port, const char *name, uint32_t build, int max_players, const void *sdata, int slen);
wr_net *wr_net_join(const char *where, const char *name, uint32_t build);
void wr_net_close(wr_net *n);   /* tells the others (BYE) */
/* the version text sent beside the build number (HELLO, TELL): for the "please update" messages; set before host /
 * join */
void wr_net_set_version_text(const char *ver);

int  wr_net_poll(wr_net *n, wr_net_event *ev);   /* 1 = an event in *ev; call until 0, every frame */
int  wr_net_send(wr_net *n, int to, const void *data, int len, int reliable);   /* 0 = not sent */
int  wr_net_self(const wr_net *n);
int  wr_net_is_host(const wr_net *n);
int  wr_net_peer_on(const wr_net *n, int id);
const char *wr_net_peer_name(const wr_net *n, int id);
int  wr_net_peer_rtt(const wr_net *n, int id);   /* ms, -1 unknown */
int  wr_net_count(const wr_net *n);              /* peers in the session, us included */
void wr_net_set_started(wr_net *n, int started);  /* host: the game runs - LAN lists it, new guests are refused */
void wr_net_set_sdata(wr_net *n, const void *sdata, int slen);   /* host: new settings to everyone */
void wr_net_kick(wr_net *n, int id);              /* host */
uint16_t wr_net_port(const wr_net *n);

/* LAN search: start, then read the list every frame (hosts answering within the last few seconds) */
int  wr_net_lan_start(void);
int  wr_net_lan_list(wr_net_lan_entry *out, int max);
void wr_net_lan_stop(void);
/* also ask this address ("host:port" or a code) every second - a host on the internet appears in the same list */
void wr_net_lan_add(const char *where);

/* join codes: an IPv4 address and port as "XXXX-XXXX-XXXX" (Crockford base 32, a check letter) and back */
int  wr_net_code_make(const char *addr, char *out, size_t cap);
int  wr_net_code_parse(const char *code, char *addr, size_t cap);
/* symbol codes: WR_NET_SYM_PLACES symbols of WR_NET_SYM_COUNT (the game shows its own pictures for 0..30). They carry
   an IPv4 address, the port as WR_NET_PORT + 0..7 and a 4-bit check; make returns 0 when the port is outside that
   range (then only the long code works) */
#define WR_NET_SYM_COUNT 31
#define WR_NET_SYM_PLACES 8
int  wr_net_sym_make(const char *addr, uint8_t out[WR_NET_SYM_PLACES]);
int  wr_net_sym_parse(const uint8_t sym[WR_NET_SYM_PLACES], char *addr, size_t cap);
/* this machine's LAN address ("192.168.1.20"), for the host's screen */
int  wr_net_local_addr(char *out, size_t cap);

/* the host's way in from the internet (wr_net_nat.c): a background thread tries UPnP, then NAT-PMP, and asks STUN
   for the public address. nat_state never blocks; pub = "203.0.113.7:27820" for the join code. */
enum { WR_NET_NAT_NONE, WR_NET_NAT_WORKING, WR_NET_NAT_OPEN /* port mapped */, WR_NET_NAT_CLOSED /* address only */ };
void wr_net_nat_start(uint16_t port);
int  wr_net_nat_state(char *pub, size_t cap, char *method, size_t mcap);
void wr_net_nat_stop(void);   /* removes the mapping */

#endif
