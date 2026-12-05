/*
 * winrecomp runtime - the host's way in from the internet (GTA 2 M9.2, 2026-12-05). See wr_net.h (wr_net_nat_*).
 *
 * In a background thread, never blocking the game:
 *   1. UPnP IGD: SSDP search (239.255.255.250:1900), the router's description, AddPortMapping UDP port -> us
 *      (WANIPConnection:1/2 or WANPPPConnection:1); GetExternalIPAddress.
 *   2. NAT-PMP (RFC 6886, also answered by PCP routers): map request to the gateway on UDP 5351.
 *   3. STUN (RFC 5389) binding request from the game port's own address family, for the public address the
 *      internet sees (also without a mapping: on a full-cone NAT that is enough).
 * The mapping is removed again by wr_net_nat_stop (UPnP DeletePortMapping, NAT-PMP lifetime 0).
 * Without any of them, the host sees "open UDP <port> on your router" and the code still carries its public
 * address (the guest can try; a forwarded port works).
 */
#include "wr_net.h"
#ifdef WR_NET_STANDALONE
uint32_t wr_time_ms(void);
void wr_log(const char *fmt, ...);
#else
#include "wr.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#define sock_close closesocket
static void set_timeout(sock_t s, int ms) { DWORD t = (DWORD)ms; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof t); }
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#define sock_close close
static void set_timeout(sock_t s, int ms) { struct timeval t = { ms / 1000, (ms % 1000) * 1000 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t); }
#endif

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thr;
static int g_running, g_state;          /* WR_NET_NAT_* */
static uint16_t g_port;
static char g_public[48], g_method[24];
static char g_ctl_url[256], g_ctl_host[64], g_service[80];
static int g_ctl_port, g_pmp_ok;
static char g_gateway[48], g_local[48];

static void set_result(int state, const char *pub, const char *method)
{
    pthread_mutex_lock(&g_mu);
    g_state = state;
    if (pub)
        snprintf(g_public, sizeof g_public, "%s", pub);
    if (method)
        snprintf(g_method, sizeof g_method, "%s", method);
    pthread_mutex_unlock(&g_mu);
}

/* ---- tiny HTTP (UPnP) -------------------------------------------------------------------------------------- */

static int parse_url(const char *url, char *host, size_t hcap, int *port, const char **path)
{
    if (strncmp(url, "http://", 7))
        return 0;
    const char *h = url + 7, *e = h;
    while (*e && *e != ':' && *e != '/')
        e++;
    if ((size_t)(e - h) >= hcap)
        return 0;
    memcpy(host, h, (size_t)(e - h));
    host[e - h] = 0;
    *port = 80;
    if (*e == ':')
        *port = atoi(e + 1);
    while (*e && *e != '/')
        e++;
    *path = *e ? e : "/";
    return 1;
}

/* one request, the whole answer into buf (0-terminated); returns its length or -1 */
static int http(const char *host, int port, const char *req, char *buf, int cap)
{
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == SOCK_BAD)
        return -1;
    set_timeout(s, 2000);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &a.sin_addr) != 1 || connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        sock_close(s);
        return -1;
    }
    int len = (int)strlen(req), o = 0;
    while (o < len) {
        int r = (int)send(s, req + o, len - o, 0);
        if (r <= 0)
            break;
        o += r;
    }
    int n = 0;
    for (;;) {
        int r = (int)recv(s, buf + n, cap - 1 - n, 0);
        if (r <= 0)
            break;
        n += r;
        if (n >= cap - 1)
            break;
    }
    buf[n] = 0;
    sock_close(s);
    return n;
}

/* the text between <tag> and </tag> (first match, from p) */
static const char *xml_get(const char *p, const char *tag, char *out, size_t cap)
{
    char open[64], close[64];
    snprintf(open, sizeof open, "<%s>", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    const char *a = strstr(p, open);
    if (!a)
        return NULL;
    a += strlen(open);
    const char *b = strstr(a, close);
    if (!b || (size_t)(b - a) >= cap)
        return NULL;
    memcpy(out, a, (size_t)(b - a));
    out[b - a] = 0;
    return b;
}

static int soap(const char *action, const char *args, char *buf, int cap)
{
    static char req[4096];
    char body[2048];
    snprintf(body, sizeof body,
             "<?xml version=\"1.0\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
             "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:%s xmlns:u=\"%s\">%s</u:%s>"
             "</s:Body></s:Envelope>", action, g_service, args, action);
    snprintf(req, sizeof req,
             "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: text/xml; charset=\"utf-8\"\r\n"
             "SOAPAction: \"%s#%s\"\r\nContent-Length: %d\r\nConnection: close\r\n\r\n%s",
             g_ctl_url, g_ctl_host, g_ctl_port, g_service, action, (int)strlen(body), body);
    int n = http(g_ctl_host, g_ctl_port, req, buf, cap);
    return n > 0 && strstr(buf, " 200 ") != NULL;
}

static int upnp_find(void)
{
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == SOCK_BAD)
        return 0;
    set_timeout(s, 700);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(1900);
    inet_pton(AF_INET, "239.255.255.250", &a.sin_addr);
    static const char *const st[] = { "urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                                      "urn:schemas-upnp-org:device:InternetGatewayDevice:2",
                                      "urn:schemas-upnp-org:service:WANIPConnection:1" };
    char loc[256] = "";
    for (int round = 0; round < 2 && !loc[0]; round++) {
        for (int i = 0; i < 3; i++) {
            char m[256];
            int l = snprintf(m, sizeof m, "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\n"
                                          "MX: 1\r\nST: %s\r\n\r\n", st[i]);
            sendto(s, m, l, 0, (struct sockaddr *)&a, sizeof a);
        }
        char buf[1500];
        for (int k = 0; k < 8 && !loc[0]; k++) {
            struct sockaddr_in from;
            socklen_t fl = sizeof from;
            int r = (int)recvfrom(s, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &fl);
            if (r <= 0)
                break;
            buf[r] = 0;
            for (char *p = buf; *p; p++) {
                if ((p == buf || p[-1] == '\n') && (!strncmp(p, "LOCATION:", 9) || !strncmp(p, "Location:", 9) ||
                                                    !strncmp(p, "location:", 9))) {
                    p += 9;
                    while (*p == ' ')
                        p++;
                    size_t n = strcspn(p, "\r\n");
                    if (n < sizeof loc) {
                        memcpy(loc, p, n);
                        loc[n] = 0;
                    }
                    inet_ntop(AF_INET, &from.sin_addr, g_gateway, sizeof g_gateway);
                    break;
                }
            }
        }
    }
    sock_close(s);
    if (!loc[0])
        return 0;
    /* the description: find a WAN connection service and its control URL */
    char host[64];
    int port;
    const char *path;
    if (!parse_url(loc, host, sizeof host, &port, &path))
        return 0;
    static char buf[65536], req[512];
    snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n\r\n", path, host, port);
    if (http(host, port, req, buf, sizeof buf) <= 0)
        return 0;
    static const char *const svc[] = { "urn:schemas-upnp-org:service:WANIPConnection:2",
                                       "urn:schemas-upnp-org:service:WANIPConnection:1",
                                       "urn:schemas-upnp-org:service:WANPPPConnection:1" };
    for (int i = 0; i < 3; i++) {
        const char *p = strstr(buf, svc[i]);
        char ctl[200];
        if (p && xml_get(p, "controlURL", ctl, sizeof ctl)) {
            snprintf(g_service, sizeof g_service, "%s", svc[i]);
            snprintf(g_ctl_host, sizeof g_ctl_host, "%s", host);
            g_ctl_port = port;
            if (!strncmp(ctl, "http://", 7)) {
                const char *cp;
                if (!parse_url(ctl, g_ctl_host, sizeof g_ctl_host, &g_ctl_port, &cp))
                    return 0;
                snprintf(g_ctl_url, sizeof g_ctl_url, "%s", cp);
            } else {
                snprintf(g_ctl_url, sizeof g_ctl_url, "%s%s", ctl[0] == '/' ? "" : "/", ctl);
            }
            return 1;
        }
    }
    return 0;
}

static int upnp_map(char *pub, size_t cap)
{
    static char buf[8192];
    char args[768];
    snprintf(args, sizeof args,
             "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort><NewProtocol>UDP</NewProtocol>"
             "<NewInternalPort>%u</NewInternalPort><NewInternalClient>%s</NewInternalClient><NewEnabled>1</NewEnabled>"
             "<NewPortMappingDescription>GTA 2 Recompiled</NewPortMappingDescription><NewLeaseDuration>7200</NewLeaseDuration>",
             g_port, g_port, g_local);
    if (!soap("AddPortMapping", args, buf, sizeof buf)) {
        /* some routers only take lease 0 (unlimited) */
        char *l = strstr(args, "<NewLeaseDuration>7200");
        if (l)
            memcpy(l, "<NewLeaseDuration>0</NewLeaseDuration>    ", 42), l[42] = 0;
        if (!soap("AddPortMapping", args, buf, sizeof buf))
            return 0;
    }
    char ip[48] = "";
    if (soap("GetExternalIPAddress", "", buf, sizeof buf))
        xml_get(buf, "NewExternalIPAddress", ip, sizeof ip);
    if (ip[0])
        snprintf(pub, cap, "%s:%u", ip, g_port);
    return 1;
}

static void upnp_unmap(void)
{
    static char buf[4096];
    char args[256];
    snprintf(args, sizeof args, "<NewRemoteHost></NewRemoteHost><NewExternalPort>%u</NewExternalPort>"
                                "<NewProtocol>UDP</NewProtocol>", g_port);
    soap("DeletePortMapping", args, buf, sizeof buf);
}

/* ---- NAT-PMP ----------------------------------------------------------------------------------------------- */

static int pmp(uint32_t lifetime, char *pub, size_t cap)
{
    if (!g_gateway[0])
        return 0;
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == SOCK_BAD)
        return 0;
    set_timeout(s, 500);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(5351);
    inet_pton(AF_INET, g_gateway, &a.sin_addr);
    unsigned char q[12] = { 0, 1, 0, 0 }, r[16];
    q[4] = (unsigned char)(g_port >> 8), q[5] = (unsigned char)g_port;
    q[6] = (unsigned char)(g_port >> 8), q[7] = (unsigned char)g_port;
    q[8] = (unsigned char)(lifetime >> 24), q[9] = (unsigned char)(lifetime >> 16);
    q[10] = (unsigned char)(lifetime >> 8), q[11] = (unsigned char)lifetime;
    int ok = 0;
    for (int k = 0; k < 3 && !ok; k++) {
        sendto(s, (const char *)q, 12, 0, (struct sockaddr *)&a, sizeof a);
        int n = (int)recv(s, (char *)r, sizeof r, 0);
        ok = n >= 16 && r[1] == 129 && r[2] == 0 && r[3] == 0;
    }
    if (ok && lifetime && pub) {   /* the public address: opcode 0 */
        unsigned char q0[2] = { 0, 0 };
        sendto(s, (const char *)q0, 2, 0, (struct sockaddr *)&a, sizeof a);
        int n = (int)recv(s, (char *)r, sizeof r, 0);
        if (n >= 12 && r[1] == 128 && r[3] == 0)
            snprintf(pub, cap, "%u.%u.%u.%u:%u", r[8], r[9], r[10], r[11], g_port);
    }
    sock_close(s);
    return ok;
}

/* ---- STUN -------------------------------------------------------------------------------------------------- */

static int stun(char *pub, size_t cap)
{
    static const char *const servers[] = { "stun.l.google.com:19302", "stun.cloudflare.com:3478" };
    sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == SOCK_BAD)
        return 0;
    set_timeout(s, 800);
    /* from the game's port, so the answer shows that port's mapping (SO_REUSEADDR next to the game socket) */
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_in me;
    memset(&me, 0, sizeof me);
    me.sin_family = AF_INET;
    me.sin_port = htons(g_port);
    if (bind(s, (struct sockaddr *)&me, sizeof me) != 0) {
        me.sin_port = 0;
        bind(s, (struct sockaddr *)&me, sizeof me);
    }
    int ok = 0;
    for (int i = 0; i < 2 && !ok; i++) {
        char host[64];
        snprintf(host, sizeof host, "%s", servers[i]);
        char *c = strrchr(host, ':');
        *c = 0;
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, c + 1, &hints, &res) != 0 || !res)
            continue;
        unsigned char q[20] = { 0, 1, 0, 0, 0x21, 0x12, 0xA4, 0x42 };
        for (int k = 8; k < 20; k++)
            q[k] = (unsigned char)rand();
        unsigned char r[512];
        for (int t = 0; t < 2 && !ok; t++) {
            sendto(s, (const char *)q, 20, 0, res->ai_addr, (socklen_t)res->ai_addrlen);
            int n = (int)recv(s, (char *)r, sizeof r, 0);
            if (n < 20 || r[0] != 1 || r[1] != 1 || memcmp(r + 8, q + 8, 12))
                continue;
            for (int o = 20; o + 4 <= n;) {
                int type = r[o] << 8 | r[o + 1], len = r[o + 2] << 8 | r[o + 3];
                const unsigned char *v = r + o + 4;
                if ((type == 0x0020 || type == 0x0001) && len >= 8 && v[1] == 1 && o + 4 + 8 <= n) {
                    unsigned port = (unsigned)(v[2] << 8 | v[3]);
                    unsigned char ip[4] = { v[4], v[5], v[6], v[7] };
                    if (type == 0x0020) {
                        port ^= 0x2112;
                        ip[0] ^= 0x21, ip[1] ^= 0x12, ip[2] ^= 0xA4, ip[3] ^= 0x42;
                    }
                    snprintf(pub, cap, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], port);
                    ok = 1;
                    break;
                }
                o += 4 + ((len + 3) & ~3);
            }
        }
        freeaddrinfo(res);
    }
    sock_close(s);
    return ok;
}

/* ---- the thread -------------------------------------------------------------------------------------------- */

static void *nat_thread(void *arg)
{
    (void)arg;
    char pub[48] = "";
    wr_net_local_addr(g_local, sizeof g_local);
    if (upnp_find() && upnp_map(pub, sizeof pub)) {
        wr_log("net: UPnP opened UDP %u on the router %s (public %s)", g_port, g_gateway, pub[0] ? pub : "?");
        if (!pub[0])
            stun(pub, sizeof pub);
        set_result(WR_NET_NAT_OPEN, pub, "UPnP");
        return NULL;
    }
    if (!g_gateway[0] && g_local[0]) {   /* no SSDP answer: the usual x.y.z.1 */
        snprintf(g_gateway, sizeof g_gateway, "%s", g_local);
        char *d = strrchr(g_gateway, '.');
        if (d)
            strcpy(d, ".1");
    }
    if (pmp(7200, pub, sizeof pub)) {
        g_pmp_ok = 1;
        wr_log("net: NAT-PMP opened UDP %u on %s (public %s)", g_port, g_gateway, pub[0] ? pub : "?");
        if (!pub[0])
            stun(pub, sizeof pub);
        set_result(WR_NET_NAT_OPEN, pub, "NAT-PMP");
        return NULL;
    }
    if (stun(pub, sizeof pub)) {
        wr_log("net: no UPnP / NAT-PMP; public address %s (STUN) - open UDP %u on the router if guests cannot join",
               pub, g_port);
        set_result(WR_NET_NAT_CLOSED, pub, "STUN");
        return NULL;
    }
    wr_log("net: no UPnP / NAT-PMP / STUN answer - LAN only, or open UDP %u by hand", g_port);
    set_result(WR_NET_NAT_NONE, NULL, "none");
    return NULL;
}

void wr_net_nat_start(uint16_t port)
{
    wr_net_nat_stop();
    g_port = port;
    g_public[0] = g_method[0] = g_gateway[0] = g_ctl_url[0] = 0;
    g_pmp_ok = 0;
    g_state = WR_NET_NAT_WORKING;
    if (pthread_create(&g_thr, NULL, nat_thread, NULL) == 0)
        g_running = 1;
    else
        g_state = WR_NET_NAT_NONE;
}

int wr_net_nat_state(char *pub, size_t cap, char *method, size_t mcap)
{
    pthread_mutex_lock(&g_mu);
    int s = g_state;
    if (pub)
        snprintf(pub, cap, "%s", g_public);
    if (method)
        snprintf(method, mcap, "%s", g_method);
    pthread_mutex_unlock(&g_mu);
    return s;
}

void wr_net_nat_stop(void)
{
    if (!g_running)
        return;
    pthread_join(g_thr, NULL);   /* at most a few seconds, only when a search is still running */
    g_running = 0;
    if (g_ctl_url[0] && g_state == WR_NET_NAT_OPEN && !strcmp(g_method, "UPnP"))
        upnp_unmap();
    if (g_pmp_ok)
        pmp(0, NULL, 0);
    g_state = WR_NET_NAT_NONE;
}
