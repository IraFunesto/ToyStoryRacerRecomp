#include <stdarg.h>
#include "psx_modrb.h"
extern void psx_dispatch_call(struct CPUState* cpu, uint32_t addr, uint32_t return_addr);
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "cpu_state.h"
#include "mod_plugins.h"
#include "mod_memory.h"
#include "tsr_online.h"
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#endif

/* Toy Story Racer - two players online (input lockstep).
 *
 * The game's own two-player mode runs on both PCs, from the same state:
 * when the other player joins, the host measures the network delay, sends
 * its save state, then every frame each PC sends the buttons of its own
 * player (host = port 1, the one who joins = port 2) and the game advances
 * only with both players' buttons of that frame, taken a few frames late so
 * the network has time to bring them. The PlayStation side computes exactly
 * the same on both PCs from the same state and buttons; a checksum of the
 * main RAM is compared every few seconds to catch a split.
 *
 * Started by the game's menu (tsr_online_host / tsr_online_join) or, for
 * tests, by the environment: TSR_ONLINE=host|join, TSR_ONLINE_ADDR (join),
 * TSR_ONLINE_PORT (default 27450), TSR_ONLINE_DELAY (frames; default:
 * measured from the ping). A host waiting for a player announces itself on
 * the local networks (UDP port + 1), so the join window can list it. */

#define STATE_SLOT     12            /* the runtime's own slot past the user's 12 (SAVESTATE_PROTOCOL_SLOT) */
#define MIN_DELAY      2
#define MAX_DELAY      16
#define RING           64            /* frames of buttons kept */
#define CHECK_EVERY    120           /* frames between RAM checksums */
#define PINGS          8             /* round trips measured before the start */
#define FRAME_MS       17            /* a frame, rounded up (60 Hz; 50 Hz is slower) */
#define CONNECT_MS     15000         /* join: give up when the host does not answer */
#define MAGIC          0x52535354u   /* "TSSR" */
#define BEACON_MAGIC   0x42535354u   /* "TSSB" */
#define VERSION        17u

enum { ROLE_NONE, ROLE_HOST, ROLE_JOIN };
enum { ST_OFF, ST_WAIT, ST_PING, ST_SAVE, ST_SEND, ST_DRAIN, ST_RELOAD, ST_LOAD, ST_PLAY, ST_DEAD };
enum { MSG_HELLO = 1, MSG_STATE = 2, MSG_PAD = 3, MSG_CHECK = 4,
       MSG_PING = 5, MSG_PONG = 6, MSG_DELAY = 7, MSG_SETTINGS = 8, MSG_MARGIN = 9,
       MSG_SESSION = 10, MSG_RESYNC = 11, MSG_RULES = 12 };

/* Up to four players: the host and up to three who join, each connected to
 * the host only (a star). Every PC sends its own player's buttons to the
 * host; the host passes each player's on to the others. Player 1 is the
 * host, 2 the first who joined (the game's two players: ports 1 and 2), 3
 * and 4 the next ones, who drive the game's karts 3 and 4 (below). */
#define MAX_PLAYERS    4
#define MAX_PEERS      (MAX_PLAYERS - 1)

typedef struct {
    uint32_t frame, slot;
    PSXModPad pad;
} PadMsg;

typedef struct {   /* the room announcement */
    uint32_t magic, version, port, game;
    char name[32];
} Beacon;

static int s_role, s_state, s_delay = 3, s_delay_fixed;
static int s_view = -1;             /* split screen: the view shown, -1 both */
static int s_failed;                /* the last session ended badly */
static char s_peer_addr[64] = "127.0.0.1";
static int s_port = TSR_ONLINE_PORT;
static char s_message[256] = "";
static uint32_t s_game;             /* this game's code, to refuse another version */
static int s_slot;                  /* this PC's player: 0 the host, 1.. in the order they joined */
static int s_slots = 2;             /* players in the session */
static int s_start_req;             /* host: start with the players here (the menu's Start) */
static int s_join_loading;          /* join: the host's state is loading */
static uint8_t* s_send_data;        /* host: the state being sent, loaded once it has gone */
static size_t s_send_size;
static uint32_t s_send_start;
/* Each start state begins an epoch, carried with every player's buttons
 * (slot | epoch << 8) and with the checks: what is still on the way from
 * before a resync is dropped, not taken for the new frames. */
static uint32_t s_epoch;
#define PAD_TAG(slot) ((uint32_t)(slot) | (s_epoch << 8))
static int tag_ok(uint32_t tag) { return (tag >> 8) == (s_epoch & 0xFFFFFFu) && (tag & 0xFFu) < MAX_PLAYERS; }
static int s_state_in;              /* join: a new start state from the host is here */
static int s_resyncing;             /* the state now on its way is a resync's, not the start's */
static int s_resync_wanted;         /* host: the games differ, send the state again (2: at once) */
static uint32_t s_resync_at, s_resync_gap;
static int s_rb_refused;            /* a rollback could not be made: waiting for the host's game */
#if defined(_WIN32)
typedef struct {                    /* another PC (the host's: those who joined; theirs: the host) */
    SOCKET sock;
    uint32_t ip;                    /* its address (network order) */
    int32_t margin;                 /* its widescreen margin (the host's: the one all use) */
    uint8_t* rx;                    /* receive buffer */
    size_t rx_len, rx_cap;
    uint8_t* tx;                    /* what the network has not taken yet */
    size_t tx_len, tx_off, tx_cap;
    int slot;                       /* its player */
    int ready;                      /* hello and settings checked */
    struct sockaddr_in udp;         /* where its UDP comes from (host: learned) */
    int udp_ok;
    uint32_t peer_ms, peer_ms_at;   /* its last send time, and when it came */
    int bonus;                      /* lockstep: frames more it asks for */
    float ahead;                    /* rollback: frames it runs past its confirmed ones */
    int pongs;
    DWORD rtt_max;
    uint32_t rbc[8], rbc_f[8];      /* rollback: its checksums */
    uint32_t check, check_frame;    /* lockstep: its checksum */
    int check_ok;
    int differs;                    /* checks in a row that did not match */
} Peer;
static Peer s_peer[MAX_PEERS];
static int s_npeers;
static int32_t s_margin_used = -1, s_margin_told = -1;   /* margin_tick */
static SOCKET s_listen = INVALID_SOCKET;
static SOCKET s_pending = INVALID_SOCKET;   /* join: the connect in progress */
static SOCKET s_beacon = INVALID_SOCKET;
static DWORD s_connect_start, s_next_try, s_next_beacon;
static DWORD s_ping_sent[PINGS];
static int s_pings_sent;
static CRITICAL_SECTION s_req_lock;
#endif
/* requests from other threads (the join window) */
static volatile int s_req;          /* 0 none, 1 host, 2 join, 3 cancel */
static char s_req_addr[64];
static int s_req_port;

static uint32_t s_frame;             /* lockstep frame */
static PSXModPad s_pad[MAX_PLAYERS][RING];    /* every player's buttons, this PC's too */
static uint32_t s_have[MAX_PLAYERS][RING];    /* frame number + 1 stored at each slot */
static uint32_t s_at[MAX_PLAYERS][RING];      /* test (TSR_ONLINE_LAG ms): when they count as arrived */
static uint32_t s_newest[MAX_PLAYERS];        /* newest frame + 1 stored, per player */
/* Rollback play (TSR_ONLINE_RB on every PC): this PC plays each frame at
 * once, with the other players' buttons when they are here and a guess (the
 * last ones known) when they are not; when the real ones arrive and differ,
 * the machine goes back to that frame (psx_modrb) and replays up to now. */
#define RB_WINDOW      10   /* frames this PC may run past the others' last confirmed buttons */
/* Frames this PC's own buttons are late: as many as the network takes one way
 * (1 to 4, from the ping), so most of the others' arrive in time and few
 * frames are guessed wrong and played again. */
static int s_rb_local = 1, s_ping_delay = MIN_DELAY + 1;
#define RB_LOCAL_DELAY s_rb_local
static int s_rb;                       /* rollback play is on */
static uint32_t s_rb_confirmed;        /* the frames below were played with the real buttons */
static PSXModPad s_used[MAX_PLAYERS][RING];   /* the buttons each frame was played with */
static uint32_t s_used_tag[RING];      /* frame + 1 */
static PSXModPad s_last[MAX_PLAYERS];  /* the newest real buttons known (the guess) */
static uint32_t s_last_frame[MAX_PLAYERS];
static uint32_t s_rb_rollbacks, s_rb_deepest, s_rb_stalls, s_rb_guessed, s_rb_slowed;
static float s_rb_ahead_avg;           /* frames past the confirmed ones, here */
static uint32_t s_rbc_mine[8], s_rbc_mine_f[8], s_rbc_sent;
static uint32_t s_check_frame, s_check_mine;
static int s_check_mine_ok;
static uint32_t s_crc, s_crc_next, s_crc_frame;   /* the check in progress (ram_checksum_part) */
/* The buttons also go by UDP, each packet with one player's last UDP_FRAMES
 * frames: a lost packet costs nothing (the next one brings its frames again)
 * and TCP's resend after a loss -- a stall of a fifth of a second or more on
 * a home connection -- no longer holds the game. The TCP copy stays, for
 * networks that let no UDP through. */
#define UDP_FRAMES   16
#define UDP_MAGIC    0x55535354u   /* "TSSU" */
typedef struct {
    uint32_t magic, slot;             /* whose buttons */
    uint32_t newest, have;            /* frames newest-UDP_FRAMES+1 .. newest; bit i: pad[i] is known */
    uint32_t sent_ms, echo_ms, hold_ms;   /* round trip: the receiver's last time, held here */
    uint32_t ask_lead;                /* frames more the sender asks for: it had to wait */
    PSXModPad pad[UDP_FRAMES];
} UdpPads;
#if defined(_WIN32)
static SOCKET s_udp = INVALID_SOCKET;
#endif
static uint32_t s_last_sent;       /* the newest frame whose buttons were sent */
static int s_send_delay;           /* frames ahead this PC sends its buttons (adapts) */
static uint32_t s_delay_drop_at;   /* not lowered before this time */
static float s_rtt_est;            /* round trip, ms (decaying maximum) */
static int s_loss_bonus;           /* frames more this PC asks for after its waits, fading */
static uint32_t s_loss_bonus_drop_at;
/* the connection's log (tsr_online.log): waits, round trip, delay */
static uint32_t s_stat_start, s_stat_waits, s_stat_wait_ms, s_stat_wait_max, s_stat_udp, s_stat_frames;
/* this PC's own time per frame (from the end of one lockstep step to the
 * start of the next: the game, the drawing, the pacing), in ms */
static double s_work_sum, s_work_max, s_prev_exit;
static uint32_t s_work_n, s_work_over18, s_work_over21;

static void xp_session(int slots, int slot);   /* players 3-4 (below) */

static int env_on(const char* name) {   /* set and not empty */
    const char* v = getenv(name);
    return v && v[0];
}

/* rollback play chosen (mod option; TSR_ONLINE_RB=1/0 overrides, for tests) */
static int rb_wanted(void) {
    const char* e = getenv("TSR_ONLINE_RB");
    char v[16];
    if (e && e[0]) return e[0] != '0';
    return psx_mod_option_value("toystoryracer.widescreen", "online", "netcode", v, sizeof v) && strcmp(v, "rollback") == 0;
}

static void say(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_message, sizeof s_message, fmt, ap);
    va_end(ap);
    fprintf(stdout, "TSR ONLINE: %s\n", s_message);
    fflush(stdout);
    FILE* f = fopen("tsr_online.log", "a");
    if (f) {
#if defined(_WIN32)
        SYSTEMTIME t;
        GetLocalTime(&t);
        fprintf(f, "%02u:%02u:%02u %s\n", t.wHour, t.wMinute, t.wSecond, s_message);
#else
        fprintf(f, "%s\n", s_message);
#endif
        fclose(f);
    }
}

/* ---- state for the menus ---------------------------------------------- */

int tsr_online_status(void) {
    switch (s_state) {
    case ST_WAIT: return s_role == ROLE_HOST ? TSR_ONLINE_WAITING : TSR_ONLINE_CONNECTING;
    case ST_PING: case ST_SAVE: case ST_SEND: case ST_DRAIN: case ST_RELOAD: case ST_LOAD:
        return s_resyncing ? TSR_ONLINE_PLAYING : TSR_ONLINE_STARTING;
    case ST_PLAY: return TSR_ONLINE_PLAYING;
    case ST_DEAD: return s_failed ? TSR_ONLINE_FAILED : TSR_ONLINE_OFF;
    default: return TSR_ONLINE_OFF;
    }
}

const char* tsr_online_message(void) { return s_message; }
int tsr_online_is_host(void) { return s_role == ROLE_HOST; }

#if defined(_WIN32)
static int net_ready(void) {
    static int s_ok = -1;
    if (s_ok < 0) {
        WSADATA wsa;
        s_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }
    return s_ok;
}

static void request(int what, const char* addr, int port) {
    EnterCriticalSection(&s_req_lock);
    if (addr) snprintf(s_req_addr, sizeof s_req_addr, "%s", addr);
    s_req_port = port > 0 && port < 65536 ? port : TSR_ONLINE_PORT;
    s_req = what;
    LeaveCriticalSection(&s_req_lock);
}
#endif

void tsr_online_host(int port) {
#if defined(_WIN32)
    request(1, NULL, port);
#else
    (void)port;
#endif
}

void tsr_online_join(const char* addr, int port) {
#if defined(_WIN32)
    request(2, addr, port);
#else
    (void)addr; (void)port;
#endif
}

void tsr_online_cancel(void) {
#if defined(_WIN32)
    request(3, NULL, 0);
#endif
}

/* the disc this build is made for (the disc projects get their own id):
 * both PCs need the same one */
static uint32_t game_code_hash(void) {
    const char* disc = "SLES-03398";
    uint32_t h = 2166136261u;
    for (const char* c = disc; *c; c++) { h ^= (uint8_t)*c; h *= 16777619u; }
    return h;
}

#if defined(_WIN32)
static void close_sock(SOCKET* s) {
    if (*s != INVALID_SOCKET) closesocket(*s);
    *s = INVALID_SOCKET;
}

static void peer_close(Peer* p) {
    close_sock(&p->sock);
    p->rx_len = 0;
    p->tx_len = p->tx_off = 0;
    p->udp_ok = 0;
    p->ready = 0;
}

/* end the session; failed: tell the menu something went wrong */
extern int g_tsr_rules_on, g_tsr_rule_overclock, g_tsr_rule_music;   /* the widescreen plugin's */
void tsr_own_rules(int* overclock, int* music);
static void far_words(int on);
static void close_all(int failed, const char* why) {
    const int was_on = s_state != ST_OFF && s_state != ST_DEAD;
    for (int i = 0; i < MAX_PEERS; ++i) peer_close(&s_peer[i]);
    s_npeers = 0;
    close_sock(&s_listen);
    close_sock(&s_pending);
    close_sock(&s_beacon);
    close_sock(&s_udp);
    psx_modrb_disable();
    psx_mod_set_widescreen_x_margin(-1);   /* this PC's own again */
    g_tsr_rules_on = 0;
    far_words(0);
    s_margin_used = s_margin_told = -1;
    s_failed = failed;
    s_state = ST_DEAD;
    s_view = -1;
    s_start_req = 0;
    s_join_loading = 0;
    s_resyncing = 0;
    free(s_send_data); s_send_data = NULL;
    s_slot = 0;
    s_slots = 2;
    xp_session(0, 0);
    {   /* this PC alone again */
        extern int g_psx_mod_lockstep, g_cdrom_savestate_boost_off;
        g_psx_mod_lockstep = 0;
        g_cdrom_savestate_boost_off = 0;
    }
    if (was_on || failed) say("%s (frame %u)", why, s_frame);
}

#define TX_MAX (64u << 20)   /* a PC that takes nothing for this long is gone */

/* Give the network what it takes now; the rest waits for the next call: a
 * full send buffer (the start state on a slow upload) never holds the game.
 * 0 when the connection is gone. */
static int flush(Peer* p) {
    if (p->sock == INVALID_SOCKET) return 0;
    while (p->tx_off < p->tx_len) {
        const size_t left = p->tx_len - p->tx_off;
        const int n = send(p->sock, (const char*)p->tx + p->tx_off, (int)(left > 65536 ? 65536 : left), 0);
        if (n == SOCKET_ERROR) return WSAGetLastError() == WSAEWOULDBLOCK;
        p->tx_off += (size_t)n;
    }
    p->tx_off = p->tx_len = 0;
    return 1;
}

static int tx_pending(void) {
    for (int i = 0; i < s_npeers; ++i) if (s_peer[i].tx_len > s_peer[i].tx_off) return 1;
    return 0;
}

static int enqueue(Peer* p, const void* data, size_t len) {
    if (p->sock == INVALID_SOCKET) return 0;
    if (p->tx_len + len > p->tx_cap) {
        if (p->tx_off) {   /* drop what was sent */
            memmove(p->tx, p->tx + p->tx_off, p->tx_len - p->tx_off);
            p->tx_len -= p->tx_off; p->tx_off = 0;
        }
        if (p->tx_len + len > TX_MAX) return 0;
        if (p->tx_len + len > p->tx_cap) {
            size_t cap = p->tx_cap ? p->tx_cap : 65536;
            while (cap < p->tx_len + len) cap *= 2;
            uint8_t* n = (uint8_t*)realloc(p->tx, cap);
            if (!n) return 0;
            p->tx = n; p->tx_cap = cap;
        }
    }
    memcpy(p->tx + p->tx_len, data, len);
    p->tx_len += len;
    return 1;
}

/* (head and body in one go: one packet, not two) */
static int send_msg(Peer* p, uint32_t type, const void* body, uint32_t len) {
    uint32_t head[2] = { type, len };
    return enqueue(p, head, sizeof head) && (!len || enqueue(p, body, len)) && flush(p);
}

/* to every other PC; 0 when a connection broke */
static int send_msg_all(uint32_t type, const void* body, uint32_t len) {
    int ok = 1;
    for (int i = 0; i < s_npeers; ++i) ok &= send_msg(&s_peer[i], type, body, len);
    return ok;
}

/* The widescreen margin all the PCs use: the largest of their own (see
 * MSG_MARGIN). A window's own is not known at once (a PC that connects while
 * the game starts said 0, and the sides stayed empty for the whole match) and
 * changes with the window, so it is looked at on every poll. The host tells
 * the largest; a race under way goes on from the host's game sent again, as
 * the margin counts in the game itself. It never shrinks within a session. */
static void margin_tick(void) {
    const int32_t own = psx_mod_own_widescreen_x_margin();
    int32_t use = s_margin_used > 0 ? s_margin_used : 0;
    if (!s_npeers || env_on("TSR_ONLINE_OWNMARGIN")) return;   /* test: each PC its own margin */
    if (s_role == ROLE_HOST) {
        if (own > use) use = own;
        for (int i = 0; i < s_npeers; ++i) if (s_peer[i].margin > use) use = s_peer[i].margin;
        if (use != s_margin_told) {
            s_margin_told = use;
            send_msg_all(MSG_MARGIN, &use, 4);
            if (s_state == ST_PLAY && s_margin_used >= 0 && use != s_margin_used) s_resync_wanted = 2;
        }
    } else {
        if (own != s_margin_told) {
            s_margin_told = own;
            send_msg_all(MSG_MARGIN, &own, 4);
        }
        use = s_peer[0].margin;
    }
    if (use == s_margin_used) return;
    s_margin_used = use;
    psx_mod_set_widescreen_x_margin(use);
    say("widescreen margin %d here, %d used", (int)own, (int)use);
}

/* Read what has arrived; 0 when the connection is gone. */
static int pump(Peer* p) {
    for (;;) {
        if (p->rx_len + 65536 > p->rx_cap) {
            size_t cap = p->rx_cap ? p->rx_cap * 2 : 1u << 20;
            while (p->rx_len + 65536 > cap) cap *= 2;
            uint8_t* n = (uint8_t*)realloc(p->rx, cap);
            if (!n) return 0;
            p->rx = n; p->rx_cap = cap;
        }
        int n = recv(p->sock, (char*)p->rx + p->rx_len, 65536, 0);
        if (n == 0) return 0;
        if (n == SOCKET_ERROR) return WSAGetLastError() == WSAEWOULDBLOCK;
        p->rx_len += (size_t)n;
    }
}

/* the next whole message, if one has arrived (consumed by message_done) */
static int message(Peer* p, uint32_t* type, uint8_t** body, uint32_t* len) {
    if (p->rx_len < 8) return 0;
    uint32_t t, l;
    memcpy(&t, p->rx, 4); memcpy(&l, p->rx + 4, 4);
    if (p->rx_len < 8u + l) return 0;
    *type = t; *body = p->rx + 8; *len = l;
    return 1;
}

static void message_done(Peer* p, uint32_t len) {
    memmove(p->rx, p->rx + 8 + len, p->rx_len - 8 - len);
    p->rx_len -= 8 + len;
}

static void nonblocking(SOCKET s) {
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
}

static Peer* peer_of_slot(int slot) {
    for (int i = 0; i < s_npeers; ++i) if (s_peer[i].slot == slot) return &s_peer[i];
    return NULL;
}

/* ---- the room announcement ---------------------------------------------- */

static void beacon_send_to(uint32_t addr_be, const Beacon* b) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET;
    to.sin_port = htons((u_short)(TSR_ONLINE_PORT + 1));
    to.sin_addr.s_addr = addr_be;
    sendto(s_beacon, (const char*)b, sizeof *b, 0, (struct sockaddr*)&to, sizeof to);
}

/* every second while waiting: to every network this PC is on (a VPN such as
 * Radmin is its own network; the plain broadcast goes out on one only) */
static void beacon_tick(void) {
    if ((int)(GetTickCount() - s_next_beacon) < 0) return;   /* not yet */
    s_next_beacon = GetTickCount() + 1000;
    if (s_beacon == INVALID_SOCKET) {
        s_beacon = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s_beacon == INVALID_SOCKET) return;
        BOOL on = TRUE;
        setsockopt(s_beacon, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof on);
    }
    if (!s_game) s_game = game_code_hash();
    Beacon b;
    memset(&b, 0, sizeof b);
    b.magic = BEACON_MAGIC; b.version = VERSION; b.port = (uint32_t)s_port; b.game = s_game;
    DWORD n = sizeof b.name;
    if (!GetComputerNameA(b.name, &n)) snprintf(b.name, sizeof b.name, "Toy Story Racer");
    beacon_send_to(htonl(INADDR_BROADCAST), &b);
    beacon_send_to(htonl(INADDR_LOOPBACK), &b);   /* a second copy on this PC */

    ULONG size = 16384;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    IP_ADAPTER_ADDRESSES* list = (IP_ADAPTER_ADDRESSES*)malloc(size);
    if (!list) return;
    ULONG r = GetAdaptersAddresses(AF_INET, flags, NULL, list, &size);
    if (r == ERROR_BUFFER_OVERFLOW) {
        free(list);
        list = (IP_ADAPTER_ADDRESSES*)malloc(size);
        if (!list) return;
        r = GetAdaptersAddresses(AF_INET, flags, NULL, list, &size);
    }
    if (r != NO_ERROR) { free(list); return; }
    for (IP_ADAPTER_ADDRESSES* a = list; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
            const struct sockaddr_in* in = (const struct sockaddr_in*)u->Address.lpSockaddr;
            if (in->sin_family != AF_INET) continue;
            const unsigned bits = u->OnLinkPrefixLength;
            if (bits == 0 || bits >= 31) continue;
            const uint32_t mask = 0xFFFFFFFFu << (32 - bits);
            beacon_send_to(htonl(ntohl(in->sin_addr.s_addr) | ~mask), &b);
        }
    }
    free(list);
}

/* ---- starting and ending ------------------------------------------------ */

static void start_host(int port) {
    close_all(0, "starting a new session");
    s_role = ROLE_HOST;
    s_port = port;
    s_frame = 0;
    if (!net_ready()) { close_all(1, "the network is not available"); return; }
    s_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)s_port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_listen, (struct sockaddr*)&a, sizeof a) != 0 || listen(s_listen, MAX_PEERS) != 0) {
        close_all(1, "the port is busy (another game is hosting?)");
        return;
    }
    u_long on = 1;
    ioctlsocket(s_listen, FIONBIO, &on);
    s_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_udp != INVALID_SOCKET) {
        if (bind(s_udp, (struct sockaddr*)&a, sizeof a) != 0) close_sock(&s_udp);
        else ioctlsocket(s_udp, FIONBIO, &on);
    }
    s_next_beacon = GetTickCount();
    s_state = ST_WAIT;
    say("waiting for players on port %d", s_port);
}

static void start_join(const char* addr, int port) {
    close_all(0, "starting a new session");
    s_role = ROLE_JOIN;
    s_port = port;
    s_frame = 0;
    snprintf(s_peer_addr, sizeof s_peer_addr, "%s", addr);
    if (!net_ready()) { close_all(1, "the network is not available"); return; }
    s_connect_start = s_next_try = GetTickCount();
    s_state = ST_WAIT;
    say("looking for the host at %s:%d", s_peer_addr, s_port);
}

static void take_request(void) {
    if (!s_req) return;
    EnterCriticalSection(&s_req_lock);
    const int what = s_req;
    char addr[64];
    snprintf(addr, sizeof addr, "%s", s_req_addr);
    const int port = s_req_port;
    s_req = 0;
    LeaveCriticalSection(&s_req_lock);
    if (what == 1) start_host(port);
    else if (what == 2) start_join(addr, port);
    else close_all(0, "left the online game");
}

/* The mod's options in an online game. Each PC's own: all that is picture,
 * HUD, sound, controllers. The host's for all (MSG_RULES, no question asked):
 * CPU overclock, music change, the netcode; the track's draw distance
 * with them (far_words). The same on all, or no game: what a
 * running game cannot change (below). */
extern int g_tsr_widescreen_on, g_tsr_files_on, g_tsr_memcard_on;
static char s_mismatch[32];   /* the option the other PC has otherwise */
static void game_settings(char* out, size_t cap) {
    static const struct { const char* label; const char* id; } opts[] = {
        { "POLYGON POOL", "polygon_pool" },
    };
    extern char tsr_files_voice(void);
    const char voice = g_tsr_files_on ? tsr_files_voice() : 0;
    size_t n = (size_t)snprintf(out, cap, "WIDESCREEN=%d;INSTANT LOADING=%d;INSTANT MEMORY CARD=%d;VOICES=%c;",
                                g_tsr_widescreen_on, g_tsr_files_on, g_tsr_memcard_on, voice ? voice : '-');
    for (size_t i = 0; i < sizeof opts / sizeof opts[0] && n < cap; ++i) {
        char v[32] = "-";
        if (!psx_mod_option_value("toystoryracer.widescreen", "widescreen", opts[i].id, v, sizeof v)) snprintf(v, sizeof v, "-");
        n += (size_t)snprintf(out + n, cap - n, "%s=%s;", opts[i].label, v);
    }
}

/* a connection is up: say hello, with this PC's settings */
static void peer_open(Peer* p, SOCKET sock) {
    memset(&p->udp, 0, sizeof p->udp);
    p->sock = sock;
    nonblocking(sock);
    p->rx_len = 0;
    p->tx_len = p->tx_off = 0;
    p->ready = 0;
    p->udp_ok = 0;
    p->ip = 0;
    {
        struct sockaddr_in a;
        int len = sizeof a;
        if (getpeername(sock, (struct sockaddr*)&a, &len) == 0) { p->ip = a.sin_addr.s_addr; p->udp = a; }
    }
    s_game = game_code_hash();
    uint32_t hello[3] = { MAGIC, VERSION, s_game };
    send_msg(p, MSG_HELLO, hello, sizeof hello);
    char settings[256];
    game_settings(settings, sizeof settings);
    send_msg(p, MSG_SETTINGS, settings, (uint32_t)strlen(settings) + 1u);
    p->margin = 0;
    s_margin_told = -1;   /* this PC's widescreen margin goes out with the next poll (margin_tick) */
}

/* The option the manifest writes into the program itself (the runtime puts it
 * back after every loaded state): the track's draw distance. It
 * decides which pieces the game lists: the host's (MSG_RULES), kept while the
 * session goes on, this PC's again after it. */
#define FAR_WORDS 8
static const uint32_t k_far_words[FAR_WORDS] = { 0x80010114u, 0x80010174u, 0x80010418u, 0x80010474u,
                                                 0x8004C360u, 0x8004C364u, 0x8004C384u, 0x8004C3B0u };
static uint32_t s_own_far[FAR_WORDS], s_all_far[FAR_WORDS];
static int s_far_on, s_far_kept;
static void far_words(int on) {
    if (!on && !s_far_kept) { s_far_on = 0; return; }
    if (on && !s_far_on) return;
    const uint32_t* want = on ? s_all_far : s_own_far;
    for (int i = 0; i < FAR_WORDS; ++i) {
        const uint32_t w = psx_mod_read_word(k_far_words[i]);
        if (on && !s_far_kept) s_own_far[i] = w;
        if (w != want[i]) psx_mod_write_code_word(k_far_words[i], want[i]);
    }
    s_far_kept = on;
    s_far_on = on;
}

static void far_words_loaded(void) { s_far_kept = 0; far_words(1); }   /* this PC's own are back in the program */

/* the session's per-game values, before the first frame */
static void session_reset(void) {
    {   /* The same timing on every PC: the runtime's host enhancements that
         * make PCs part are off, as under the framework's own netplay (idle
         * skip, the sound's catch-up drop, turbo loads, FMV skip -- with idle
         * skip on, the PCs' clocks drifted a few cycles apart, the disc's
         * reads and from them the voices and the sound chip followed, and the
         * games parted); and the disc's post-load boost (applied at each host
         * present). TSR_ONLINE_HOSTENH / TSR_ONLINE_CDBOOST: tests, left on. */
        extern int g_psx_mod_lockstep, g_cdrom_savestate_boost_off;
        g_psx_mod_lockstep = !env_on("TSR_ONLINE_HOSTENH");
        g_cdrom_savestate_boost_off = !env_on("TSR_ONLINE_CDBOOST");
    }
    s_mismatch[0] = 0;
    s_epoch = 0;
    s_state_in = s_resyncing = s_resync_wanted = s_rb_refused = 0;
    s_resync_at = 0;
    s_resync_gap = 3000;
    s_pings_sent = 0;
    s_crc_next = 0;   /* no check left over from an earlier session */
    if (s_role != ROLE_JOIN) s_rb = rb_wanted();   /* join: the host's (MSG_RULES) */
    s_rb_confirmed = 0;
    s_last_sent = 0;
    s_rtt_est = 0.0f;
    s_loss_bonus = 0;
    s_prev_exit = 0.0;
    s_work_sum = s_work_max = 0.0;
    s_work_n = s_work_over18 = s_work_over21 = 0;
    s_stat_start = GetTickCount();
    s_stat_waits = s_stat_wait_ms = s_stat_wait_max = s_stat_udp = s_stat_frames = 0;
    s_check_mine_ok = 0;
    for (int i = 0; i < MAX_PEERS; ++i) {
        Peer* p = &s_peer[i];
        p->peer_ms = p->peer_ms_at = 0;
        p->bonus = 0; p->ahead = 0.0f;
        p->pongs = 0; p->rtt_max = 0;
        p->check_ok = 0;
        memset(p->rbc_f, 0, sizeof p->rbc_f);
        p->differs = 0;
    }
}

/* the players this session has: this PC's view and players 3-4 */
static void session_players(int slots, int slot) {
    s_slots = slots;
    s_slot = slot;
    s_view = slot < 2 ? slot : 1;   /* split screen: each sees their own player (3-4: below) */
    xp_session(slots, slot);
}

/* how the console runs in this session: the host's options (MSG_RULES) */
static void rules_take(const int32_t r[11]) {
    memcpy(s_all_far, r + 3, sizeof s_all_far);
    s_far_on = 1;
    g_tsr_rule_overclock = r[0] >= 100 && r[0] <= 800 ? r[0] : 100;
    g_tsr_rule_music = r[1] != 0;
    g_tsr_rules_on = 1;
    s_rb = r[2] != 0;
    say("the session's rules: CPU %d%%, music change %s, %s", g_tsr_rule_overclock, r[1] ? "smooth" : "original", s_rb ? "rollback" : "lockstep");
}

/* host: the players here are the session's; tell each its player */
static void session_begin(void) {
    close_sock(&s_listen);
    close_sock(&s_beacon);
    session_reset();
    margin_tick();
    int32_t margin = s_margin_used;   /* the largest of all (MSG_MARGIN) */
    int32_t rules[11];
    tsr_own_rules(&rules[0], &rules[1]);
    rules[2] = s_rb;
    for (int i = 0; i < FAR_WORDS; ++i) rules[3 + i] = (int32_t)psx_mod_read_word(k_far_words[i]);
    rules_take(rules);
    for (int i = 0; i < s_npeers; ++i) {
        uint32_t body[2] = { (uint32_t)(i + 1), (uint32_t)(s_npeers + 1) };
        s_peer[i].slot = i + 1;
        send_msg(&s_peer[i], MSG_RULES, rules, sizeof rules);
        send_msg(&s_peer[i], MSG_SESSION, body, sizeof body);
        send_msg(&s_peer[i], MSG_MARGIN, &margin, 4);
    }
    session_players(s_npeers + 1, 0);
    s_state = ST_PING;
    say("%d players: starting", s_slots);
}

static void peer_drop(int i, const char* why) {
    say("a player was not let in: %s", why);
    peer_close(&s_peer[i]);
    Peer t = s_peer[i];   /* keeps its buffer */
    for (int k = i; k + 1 < s_npeers; ++k) s_peer[k] = s_peer[k + 1];
    s_peer[s_npeers - 1] = t;
    s_npeers--;
}

static const char* handle_message(Peer* p, uint32_t type, const uint8_t* body, uint32_t len);
static int main_menu_shown(void);
static int charsel_shown(void);

/* host: take the players who come, until the start */
static void host_wait(void) {
    beacon_tick();
    if (s_npeers < MAX_PEERS) {
        SOCKET c = accept(s_listen, NULL, NULL);
        if (c != INVALID_SOCKET) {
            peer_open(&s_peer[s_npeers], c);
            s_npeers++;
            say("a player joined (%d here)", s_npeers + 1);
        }
    } else {
        SOCKET c = accept(s_listen, NULL, NULL);   /* full: no more */
        if (c != INVALID_SOCKET) closesocket(c);
    }
    for (int i = 0; i < s_npeers; ++i) {
        Peer* p = &s_peer[i];
        const int alive = flush(p) && pump(p);
        const char* bad = NULL;
        uint32_t type, len;
        uint8_t* body;
        while (!bad && message(p, &type, &body, &len)) {
            bad = handle_message(p, type, body, len);
            message_done(p, len);
        }
        if (bad || !alive) { peer_drop(i, bad ? bad : "left"); --i; continue; }
    }
    /* the start: the host's Start, or (tests) TSR_ONLINE_PLAYERS players here */
    int ready = 0;
    for (int i = 0; i < s_npeers; ++i) ready += s_peer[i].ready;
    if (!s_npeers || ready != s_npeers) return;
    const char* want = getenv("TSR_ONLINE_PLAYERS");
    const int wanted = want && want[0] ? atoi(want) : 0;
    if (wanted >= 2 && env_on("TSR_ONLINE_START_MENU") && !main_menu_shown()) return;   /* test: from the main menu */
    /* Only from the main menu or the character select (where the players
     * wait): the state saved at the start is then one every PC can go on
     * from. Begun during a video (the intro, the demo's) all the PCs hung or
     * the rollback could not go back. */
    if (!main_menu_shown() && !charsel_shown()) return;
    if (s_start_req || (wanted >= 2 && s_npeers + 1 >= wanted) || (!wanted && s_npeers + 1 >= MAX_PLAYERS)) {
        s_start_req = 0;
        session_begin();
    }
}

/* join: connect to the host (never blocking the game: the host may be far
 * away or not there at all) */
/* join: the host's state, kept until this PC has loaded it */
static void* s_join_data;
static size_t s_join_size;
static uint32_t s_join_since, s_join_try;
static int s_join_tries;
static void join_data_free(void) { free(s_join_data); s_join_data = NULL; s_join_size = 0; }

static void try_connect(void) {
    if (s_role == ROLE_HOST) { host_wait(); return; }
    if (!psx_mod_program_started()) return;   /* the start would run over the host's game */
    if (GetTickCount() - s_connect_start > CONNECT_MS) {
        close_all(1, "no host answered at that address");
        return;
    }
    if (s_pending == INVALID_SOCKET) {
        if ((int)(GetTickCount() - s_next_try) < 0) return;   /* not yet */
        s_next_try = GetTickCount() + 1000;
        struct addrinfo hints, *res = NULL;
        char port[16];
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        snprintf(port, sizeof port, "%d", s_port);
        if (getaddrinfo(s_peer_addr, port, &hints, &res) != 0 || !res) {
            close_all(1, "that address is not valid");
            return;
        }
        s_pending = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        u_long on = 1;
        ioctlsocket(s_pending, FIONBIO, &on);
        connect(s_pending, res->ai_addr, (int)res->ai_addrlen);   /* in progress */
        freeaddrinfo(res);
    }
    fd_set wr, ex;
    FD_ZERO(&wr); FD_ZERO(&ex);
    FD_SET(s_pending, &wr); FD_SET(s_pending, &ex);
    struct timeval now = { 0, 0 };
    if (select(0, NULL, &wr, &ex, &now) <= 0) return;   /* still trying */
    if (FD_ISSET(s_pending, &ex)) {   /* refused: try again in a moment */
        close_sock(&s_pending);
        return;
    }
    Peer* h = &s_peer[0];
    s_npeers = 1;
    peer_open(h, s_pending);
    s_pending = INVALID_SOCKET;
    h->slot = 0;
    h->udp.sin_port = htons((u_short)s_port);   /* the host's game port */
    h->udp_ok = h->ip != 0;
    if (s_udp == INVALID_SOCKET) s_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_udp != INVALID_SOCKET) { u_long nb = 1; ioctlsocket(s_udp, FIONBIO, &nb); }
    session_reset();
    s_join_loading = 0;
    s_state = ST_LOAD;   /* the host's start: its player numbers, the delay, the state */
    say("connected to %s, waiting for the host to start", s_peer_addr);
}

/* CRC-32 of the PlayStation's main RAM below the frame packet buffers (each
 * PC draws its own player's view: the packets differ, the game does not read
 * them back) */
#define CHECK_END 0x80193518u
/* The checksum is spread over CHECK_PARTS frames (no hitch on the frame of
 * the check): each PC adds the same part on the same lockstep frame. */
#define CHECK_PARTS 16u

/* Memory the PCs may have otherwise with the same game: what differs here
 * alone is no desync (and must not send the host's game again). */
static int check_skips(uint32_t a) {
    /* timer readings (the file loads' times, a count or two apart on the PCs),
     * not used by the race */
    if (a == 0x800AC89Cu || a == 0x800A9DB0u || (a >= 0x800DE140u && a < 0x800DE540u)) return 1;
    /* the interrupts' own stack (ResetCallback, 0x8008D5D0: 4 KB under
     * 0x800A7F54): what finished calls left there, timer readings among it */
    if (a >= 0x800A7000u && a < 0x800A7F60u) return 1;
    /* the CD library's time limit (0x80098070: now + 960, tries, a name): set
     * by every command to the disc, one vblank apart on the PCs, and kept to
     * the next command */
    if (a >= 0x800AC610u && a < 0x800AC61Cu) return 1;
    /* the music stream's buffers: after the state's load they alternate one
     * step apart on the PCs (the disc keeps streaming) */
    if ((a >= 0x800D9000u && a < 0x800DB000u) || a == 0x800A6ED8u || a == 0x800A6EDCu) return 1;
    /* drawing only: how far this picture's packets go (each PC has its own
     * view's icons), and a point of the view on the screen */
    if (a == 0x800A9F4Cu || a == 0x800A9CE8u) return 1;
    /* players 3-4's buttons (XP_PADS): written anew every frame, a guess at the
     * moment of the check */
    if (a == 0x800AA0C4u) return 1;
    /* options the manifest writes into the program (far_words) */
    for (int i = 0; a < 0x80050000u && i < 8; ++i) if (a == k_far_words[i]) return 1;
    /* the karts' faces on the screen (0x14 bytes each, x and y first): they
     * follow each PC's progress bar and view */
    if (a >= 0x800DCA70u && a < 0x800DCA70u + 0x14u * 8u && (a - 0x800DCA70u) % 0x14u < 8u) return 1;
    /* the text drawer's (0x80033A84) last text: each PC draws its own view's
     * (Arcade battle: different from start to end, a resync every few seconds) */
    if (a == 0x800A9BD0u || a == 0x800A9DC8u) return 1;
    /* the cameras' place on the flight path (the track preview: by vblanks) */
    if (a == 0x800C2F20u + 0x5Cu || a == 0x800C2F20u + 0x88u + 0x5Cu) return 1;
    return 0;
}

static void ram_checksum_part(void) {
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    const uint32_t part = ((CHECK_END - 0x80010000u) / CHECK_PARTS + 3u) & ~3u;
    const uint32_t end = s_crc_next + part < CHECK_END ? s_crc_next + part : CHECK_END;
    uint32_t crc = s_crc;
    for (uint32_t a = s_crc_next; a < end; a += 4) {
        if (check_skips(a)) continue;
        uint32_t w = psx_mod_read_word(a);
        for (int k = 0; k < 4; k++) crc = table[(crc ^ (w >> (8 * k))) & 0xFFu] ^ (crc >> 8);
    }
    s_crc = crc;
    s_crc_next = end < CHECK_END ? end : 0u;
}

/* a player's buttons for a frame, as they arrive (more than once: UDP and
 * TCP); the host passes them on to the other players */
static void remote_store(int slot, uint32_t frame, const PSXModPad* pad) {
    static int s_lag = -1;
    if (s_lag < 0) { const char* v = getenv("TSR_ONLINE_LAG"); s_lag = v && v[0] ? atoi(v) : 0; }
    if (slot < 0 || slot >= s_slots || slot == s_slot) return;
    if (s_have[slot][frame % RING] == frame + 1) return;   /* the first copy counts */
    s_pad[slot][frame % RING] = *pad;
    s_have[slot][frame % RING] = frame + 1;
    s_at[slot][frame % RING] = GetTickCount() + (uint32_t)s_lag;
    if (frame + 1 > s_newest[slot]) s_newest[slot] = frame + 1;
    if (s_role == ROLE_HOST && s_slots > 2) {
        PadMsg m = { frame, PAD_TAG(slot), *pad };
        for (int i = 0; i < s_npeers; ++i)
            if (s_peer[i].slot != slot) send_msg(&s_peer[i], MSG_PAD, &m, sizeof m);
    }
}

/* this PC's own buttons for a frame (fixed once sent) */
static void local_store(uint32_t frame, const PSXModPad* pad) {
    s_pad[s_slot][frame % RING] = *pad;
    s_have[s_slot][frame % RING] = frame + 1;
    s_at[s_slot][frame % RING] = 0;
    if (frame + 1 > s_newest[s_slot]) s_newest[s_slot] = frame + 1;
}

static int slot_ready(int slot, uint32_t frame) {
    return s_have[slot][frame % RING] == frame + 1 &&
           (slot == s_slot || (int32_t)(GetTickCount() - s_at[slot][frame % RING]) >= 0);
}

/* every other player's buttons for the frame are here */
static int remote_ready(uint32_t frame) {
    for (int s = 0; s < s_slots; ++s)
        if (s != s_slot && !slot_ready(s, frame)) return 0;
    return 1;
}

/* The checked memory of the last two checks, kept so that a mismatch can be
 * written out (online_desync_<role>_<frame>.bin, once a session) and the two
 * PCs' files compared: by the time the other PC's checksum arrives the game
 * has moved on. */
#define RB_KEEP_WORDS ((0x80200000u - 0x80010000u) / 4u)
static uint32_t* s_rb_keep[2];
static uint32_t s_rb_keep_f[2];
static int s_rb_dumped;

static void rb_check_compare(Peer* p, uint32_t frame) {
    const uint32_t i = (frame / CHECK_EVERY) % 8u;
    if (s_rbc_mine_f[i] != frame || p->rbc_f[i] != frame || frame > s_rbc_sent) return;
    if (s_rbc_mine[i] != p->rbc[i]) {
        fprintf(stdout, "TSR ONLINE: DESYNC with player %d at frame %u (mine %08X, theirs %08X)\n", p->slot + 1, frame, s_rbc_mine[i], p->rbc[i]);
        fflush(stdout);
        /* (one alone may be a moment: data still on its way from the disc) */
        if (++p->differs >= 2 && s_role == ROLE_HOST && !s_resync_wanted) s_resync_wanted = 1;
        const uint32_t k = (frame / CHECK_EVERY) & 1u;
        if (!s_rb_dumped && s_rb_keep[k] && s_rb_keep_f[k] == frame) {
            char path[96];
            snprintf(path, sizeof path, "online_desync_p%d_%u.bin", s_slot + 1, frame);
            FILE* df = fopen(path, "wb");
            if (df) { fwrite(s_rb_keep[k], 4, RB_KEEP_WORDS, df); fclose(df); s_rb_dumped = 1; }
            say("the games differ at frame %u: memory written to %s", frame, path);
        }
    } else {
        p->differs = 0;
        if ((frame / CHECK_EVERY) % 10 == 0) say("frame %u in step with player %d", frame, p->slot + 1);
    }
    p->rbc_f[i] = 0;
}

static void check_compare(Peer* p) {
    if (!s_check_mine_ok || !p->check_ok || p->check_frame != s_check_frame) return;
    p->check_ok = 0;
    if (s_check_mine == p->check) { p->differs = 0; return; }
    fprintf(stdout, "TSR ONLINE: DESYNC with player %d at frame %u (mine %08X, theirs %08X)\n",
            p->slot + 1, s_check_frame, s_check_mine, p->check);
    fflush(stdout);
    if (++p->differs >= 2 && s_role == ROLE_HOST && !s_resync_wanted) s_resync_wanted = 1;
}

/* one arrived message other than the state; NULL, or why the other PC
 * cannot play with this one */
static const char* handle_message(Peer* p, uint32_t type, const uint8_t* body, uint32_t len) {
    if (type == MSG_PAD && len == sizeof(PadMsg)) {
        PadMsg m;
        memcpy(&m, body, sizeof m);
        if (!tag_ok(m.slot)) return NULL;   /* from before the last start state */
        m.slot &= 0xFFu;
        if (m.frame >= (s_rb ? s_rb_confirmed : s_frame) && m.frame < s_frame + RING - RB_WINDOW - 2 && !env_on("TSR_ONLINE_NOTCPPADS") &&
            (s_role == ROLE_JOIN || (int)m.slot == p->slot))   /* the host takes each player's from that player */
            remote_store((int)m.slot, m.frame, &m.pad);
    } else if (type == MSG_CHECK && len == 12) {
        uint32_t f, c, e;
        memcpy(&f, body, 4); memcpy(&c, body + 4, 4); memcpy(&e, body + 8, 4);
        if (e != s_epoch) return NULL;
        if (s_rb) {
            p->rbc[(f / CHECK_EVERY) % 8u] = c;
            p->rbc_f[(f / CHECK_EVERY) % 8u] = f;
            rb_check_compare(p, f);
            return NULL;
        }
        p->check_frame = f; p->check = c; p->check_ok = 1;
        check_compare(p);
    } else if (type == MSG_RESYNC && len == 4 && s_role == ROLE_HOST) {
        uint32_t e;                                   /* a player could not go back: the host's game again */
        memcpy(&e, body, 4);
        if (e == s_epoch) s_resync_wanted = 2;
    } else if (type == MSG_HELLO && len == 12) {
        uint32_t h[3];
        memcpy(h, body, sizeof h);
        if (h[0] != MAGIC || h[1] != VERSION) return "the other player has a different version of the mod";
        if (h[2] != s_game) return "the other player has another version of the game (all need the same disc)";
    } else if (type == MSG_SETTINGS && len > 0 && len < 256) {
        char mine[256], theirs[256];
        game_settings(mine, sizeof mine);
        memcpy(theirs, body, len);
        theirs[len - 1] = 0;
        if (strcmp(mine, theirs) != 0) {
            /* the first entry that differs, for the message */
            const char* a = mine; const char* b = theirs;
            while (*a && *b) {
                const char* ea = strchr(a, ';'); const char* eb = strchr(b, ';');
                if (!ea || !eb) break;
                if ((ea - a) != (eb - b) || strncmp(a, b, (size_t)(ea - a)) != 0) {
                    const char* eq = strchr(a, '=');
                    snprintf(s_mismatch, sizeof s_mismatch, "%.*s", eq && eq < ea ? (int)(eq - a) : 0, a);
                    break;
                }
                a = ea + 1; b = eb + 1;
            }
            if (!s_mismatch[0]) snprintf(s_mismatch, sizeof s_mismatch, "MOD");
            fprintf(stdout, "TSR ONLINE: settings here %s, there %s\n", mine, theirs);
            return "the PCs have different mod options (they must match to play together)";
        }
        p->ready = 1;
    } else if (type == MSG_MARGIN && len == 4) {
        /* The widescreen margin widens the game's own on-screen tests (which
         * objects it moves, animates or marks visible): all the PCs must use
         * the same one, whatever their screens' shapes. The largest: the
         * widest screen still sees everything; the narrower ones draw a
         * little past their sides. The host keeps the largest of all and
         * sends it again at the start. */
        int32_t theirs;
        memcpy(&theirs, body, 4);
        if (theirs < 0 || theirs > 4096) theirs = 0;
        p->margin = theirs;
        margin_tick();
    } else if (type == MSG_RULES && len == 44 && s_role == ROLE_JOIN) {
        int32_t r[11];
        memcpy(r, body, sizeof r);
        rules_take(r);
    } else if (type == MSG_SESSION && len == 8 && s_role == ROLE_JOIN) {
        uint32_t b[2];
        memcpy(b, body, sizeof b);
        if (b[1] < 2u || b[1] > MAX_PLAYERS || b[0] < 1u || b[0] >= b[1]) return "the host sent a bad start";
        session_players((int)b[1], (int)b[0]);
        say("the host started: %d players, this PC is player %d", s_slots, s_slot + 1);
    } else if (type == MSG_PING && len == 4) {
        send_msg(p, MSG_PONG, body, 4);
    } else if (type == MSG_PONG && len == 4) {
        uint32_t i;
        memcpy(&i, body, 4);
        if (i < PINGS) {
            DWORD rtt = GetTickCount() - s_ping_sent[i];
            if (rtt > p->rtt_max) p->rtt_max = rtt;
            p->pongs++;
        }
    } else if (type == MSG_DELAY && len == 4) {
        uint32_t d;
        memcpy(&d, body, 4);
        if (d <= MAX_DELAY) s_delay = s_ping_delay = (int)d;
    }
    return NULL;
}

/* everything arrived from one PC, up to the state (join: left for ST_LOAD) */
static int handle_messages(Peer* p) {
    uint32_t type, len;
    uint8_t* body;
    while (message(p, &type, &body, &len)) {
        if (type == MSG_STATE) {   /* left for ST_LOAD */
            if (s_role == ROLE_JOIN && s_state == ST_PLAY) s_state_in = 1;
            return 1;
        }
        const char* bad = handle_message(p, type, body, len);
        if (bad) { close_all(1, bad); return 0; }
        message_done(p, len);
    }
    return 1;
}

static void udp_pump(void);

/* everything arrived from every PC; 0 when the session ended */
static int net_poll(void) {
    {   /* waiting for another PC is not a stuck program: the runtime's watchdog ends those */
        extern void starvation_watchdog_heartbeat(void);
        starvation_watchdog_heartbeat();
    }
    for (int i = 0; i < s_npeers; ++i) {
        Peer* p = &s_peer[i];
        const int alive = flush(p) && pump(p);
        if (!handle_messages(p)) return 0;
        if (!alive) {
            close_all(1, s_role == ROLE_HOST ? "a player left" : "the host left");
            return 0;
        }
    }
    margin_tick();
    udp_pump();
    return 1;
}
#endif

/* ---- the online menu ------------------------------------------------------
 * On the main menu (the prompt 1 PLAYER / 2 PLAYERS / OPTIONS / SAVE) a line
 * "SELECT ONLINE" is added under the prompt. Select opens the online prompt
 * in its place: Square HOST, Circle JOIN, Cross BACK. Host waits for a player
 * (Cross cancels); Join opens a window to pick a room found on the local
 * networks or type an address and port. Everything is drawn by the game's own
 * text drawer (0x80033A84), with the game's buttons and fonts; while the
 * online menu is open the game does not see this PC's buttons. */
#define LANGUAGE      0x800A9820u   /* byte: 0 EN 1 FR 2 DE 3 IT 4 ES 5 NL */
#define ROW_1PLAYER   0x8009DF00u   /* "1 PLAYER" in the six languages */
#define TEXT_FN       0x80033A84u
#define RA_NUMBER     0x80036188u   /* the prompt's middle: a player's number */
#define RA_LBL_BOTTOM 0x80036218u   /* the prompt's parts: labels and glyphs */
#define RA_GLY_BOTTOM 0x800362C8u
#define RA_LBL_TOP    0x8003635Cu
#define RA_GLY_TOP    0x8003640Cu
#define RA_LBL_RIGHT  0x800364A4u
#define RA_GLY_RIGHT  0x80036554u
#define RA_LBL_LEFT   0x800365ECu
#define RA_GLY_LEFT   0x800366A0u
#define BTN_SELECT    0x0001u
#define BTN_START     0x0008u
#define BTN_TRIANGLE  0x1000u
#define BTN_CIRCLE    0x2000u
#define BTN_CROSS     0x4000u
#define BTN_SQUARE    0x8000u

enum { UI_IDLE, UI_MENU, UI_HOSTING, UI_JOINING, UI_NOTICE };
/* Players on this PC (main menu: Up/Down on "2 PLAYERS", 2 to 4): players
 * 3-4 then join the two-player game here (xp_sel_init_hook) */
static int s_local_n = 2;
#define ROW_2PLAYERS 0x8009DF18u   /* "2 PLAYERS" in the six languages */
#define BTN_UP   0x0010u
#define BTN_DOWN 0x0040u
enum { T_SELECT, T_HOST, T_JOIN, T_BACK, T_WAITING, T_CANCEL, T_CONNECTING, T_FAILED, T_LOST, T_SEARCH, T_SETTINGS, T_PLAY, T_WAITHOST, T_LEAVE, T_COUNT };
static const char* const s_texts[6][T_COUNT] = {
    { "SELECT  ONLINE", "HOST", "JOIN", "BACK", "WAITING FOR PLAYERS...", "CANCEL", "CONNECTING...",
      "CONNECTION FAILED", "CONNECTION LOST", "CHOOSE A ROOM...", "DIFFERENT MOD OPTION:", "PLAY", "WAITING FOR THE HOST TO START...", "SELECT  DISCONNECT" },
    { "SELECT  EN LIGNE", "HEBERGER", "REJOINDRE", "RETOUR", "EN ATTENTE D'UN JOUEUR...", "ANNULER",
      "CONNEXION...", "ECHEC DE LA CONNEXION", "CONNEXION PERDUE", "CHOISIS UNE PARTIE...", "OPTION DE MOD DIFFERENTE :", "JOUER", "EN ATTENTE DE L'HOTE...", "SELECT  DECONNEXION" },
    { "SELECT  ONLINE", "HOSTEN", "BEITRETEN", "ZURUECK", "WARTE AUF SPIELER...", "ABBRECHEN",
      "VERBINDE...", "VERBINDUNG FEHLGESCHLAGEN", "VERBINDUNG VERLOREN", "WAEHLE EIN SPIEL...", "ANDERE MOD-OPTION:", "SPIELEN", "WARTE AUF DEN HOST...", "SELECT  TRENNEN" },
    { "SELECT  ONLINE", "HOST", "JOIN", "INDIETRO", "IN ATTESA DI ALTRI GIOCATORI...", "ANNULLA",
      "CONNESSIONE...", "CONNESSIONE FALLITA", "CONNESSIONE PERSA", "SCEGLI UNA STANZA...", "OPZIONE MOD DIVERSA:", "GIOCA", "IN ATTESA CHE L'HOST INIZI...", "SELECT  DISCONNETTI" },
    { "SELECT  EN LINEA", "CREAR", "UNIRSE", "ATRAS", "ESPERANDO JUGADORES...", "CANCELAR",
      "CONECTANDO...", "CONEXION FALLIDA", "CONEXION PERDIDA", "ELIGE UNA SALA...", "OPCION DE MOD DISTINTA:", "JUGAR", "ESPERANDO AL ANFITRION...", "SELECT  DESCONECTAR" },
    { "SELECT  ONLINE", "HOSTEN", "DEELNEMEN", "TERUG", "WACHTEN OP SPELERS...", "ANNULEREN",
      "VERBINDEN...", "VERBINDING MISLUKT", "VERBINDING VERBROKEN", "KIES EEN SPEL...", "ANDERE MOD-OPTIE:", "SPELEN", "WACHTEN OP DE HOST...", "SELECT  VERBREKEN" },
};

static int s_ui = UI_IDLE;
static uint32_t s_ui_frame;          /* pad hook calls */
static uint32_t s_menu_seen = 0x80000000u;   /* s_ui_frame when the main menu prompt was last drawn */
static uint32_t s_notice_until;
static int s_notice_text;
static uint16_t s_prev_buttons = 0xFFFFu;
static int s_last_status;
static int s_in_text;                /* our own call of the drawer */
static volatile int s_window_open;   /* the join window */

static int ui_lang(void) {
    int l = psx_mod_read_byte(LANGUAGE);
    return l >= 0 && l < 6 ? l : 0;
}
static const char* ui_text(int t) { return s_texts[ui_lang()][t]; }
static int main_menu_shown(void) { return s_ui_frame - s_menu_seen < 8u; }
static uint32_t s_charsel_ui = 0x80000000u;   /* s_ui_frame of the last character select frame */
static int charsel_shown(void) { return s_ui_frame - s_charsel_ui < 8u; }

/* join: connected, waiting for the host to start */
static int waiting_host(void) { return s_role == ROLE_JOIN && s_state == ST_LOAD && !s_join_loading; }
static int players_here(void) {
#if defined(_WIN32)
    return s_role == ROLE_HOST && s_state == ST_WAIT ? s_npeers + 1 : 0;
#else
    return 0;
#endif
}

static void notice(int text) {
    s_ui = UI_NOTICE;
    s_notice_text = text;
    s_notice_until = s_ui_frame + 240;
}

#if defined(_WIN32)
static DWORD WINAPI join_window_thread(LPVOID arg);
#endif

static void open_join_window(void) {
#if defined(_WIN32)
    if (s_window_open) return;
    s_window_open = 1;
    HANDLE t = CreateThread(NULL, 0, join_window_thread, NULL, 0, NULL);
    if (t) CloseHandle(t); else s_window_open = 0;
#endif
}

/* Buttons the online menu presses for this PC's player in the game (to the
 * character select and back), frames left. */
static uint16_t s_inject;
static int s_inject_n;
static int s_in_charsel;   /* the online menu took the game to the character select */
/* The online menu was closed with a button: the game sees no buttons until
 * all are released (Cross, BACK, was still held the next frame: the game took
 * it as a new press, 1 PLAYER). */
static int s_wait_release;
static void press(uint16_t button) { s_inject = button; s_inject_n = 8; }

/* Back from the character select the online menu went to (Triangle: back). */
static void back_to_menu(void) {
    if (s_in_charsel) press(BTN_TRIANGLE);
    s_in_charsel = 0;
    s_ui = UI_IDLE;
    s_wait_release = 1;
}

/* The online menu's buttons; returns 1 when this PC's buttons are the menu's
 * (the game sees none, only what the menu presses itself). */
static int s_menu_move_snd;   /* the players' number changed: the menu's move sound, next text drawn */
static int ui_pads(PSXModPad pads[2]) {
    s_ui_frame++;
    const uint16_t now = pads[0].buttons;
    const uint16_t pressed = (uint16_t)(s_prev_buttons & ~now);   /* active low: 1 -> 0 */
    s_prev_buttons = now;
    const int status = tsr_online_status();
    if (status != s_last_status) {
        if (s_last_status == TSR_ONLINE_PLAYING && status == TSR_ONLINE_FAILED) notice(T_LOST);
        else if (status == TSR_ONLINE_FAILED) notice(s_mismatch[0] ? T_SETTINGS : T_FAILED);
        else if (status == TSR_ONLINE_STARTING || status == TSR_ONLINE_PLAYING) { s_ui = UI_IDLE; s_in_charsel = 0; }
        s_last_status = status;
    }
    int block = 1;
    if (waiting_host() && (pressed & BTN_CROSS)) { tsr_online_cancel(); back_to_menu(); return 1; }
    switch (s_ui) {
    case UI_IDLE:
        block = 0;
        if (main_menu_shown() && status != TSR_ONLINE_PLAYING && status != TSR_ONLINE_STARTING) {
            if ((pressed & BTN_UP) && s_local_n < 4) { s_local_n++; s_menu_move_snd = 1; }
            if ((pressed & BTN_DOWN) && s_local_n > 2) { s_local_n--; s_menu_move_snd = 1; }
            pads[0].buttons |= (uint16_t)(BTN_UP | BTN_DOWN);   /* the menu's own: not the game's */
        }
        if ((pressed & BTN_SELECT) && main_menu_shown() &&
            status != TSR_ONLINE_PLAYING && status != TSR_ONLINE_STARTING) {
            s_ui = UI_MENU;
            block = 1;
        }
        break;
    case UI_MENU:
        /* Host and Join both go to the two-player character select first:
         * there the game waits (on the main menu it starts its demo after a
         * minute), and the host's state the other PC receives starts there. */
        if (pressed & BTN_SQUARE) {
            tsr_online_host(TSR_ONLINE_PORT);
            s_ui = UI_HOSTING; press(BTN_CIRCLE); s_in_charsel = 1;
        } else if (pressed & BTN_CIRCLE) {
            open_join_window();
            s_ui = UI_JOINING; press(BTN_CIRCLE); s_in_charsel = 1;
        } else if (pressed & (BTN_CROSS | BTN_TRIANGLE | BTN_SELECT)) {
            s_ui = UI_IDLE;
            s_wait_release = 1;
        }
        break;
    case UI_HOSTING:
        if (pressed & BTN_CROSS) { tsr_online_cancel(); back_to_menu(); }
        else if ((pressed & BTN_START) && players_here() >= 2) s_start_req = 1;   /* play with the players here */
        break;
    case UI_JOINING:
        /* the window is up, or the join it started is connecting */
        if (!s_window_open && status != TSR_ONLINE_CONNECTING && status != TSR_ONLINE_STARTING) back_to_menu();
        else if (!s_window_open && (pressed & BTN_CROSS)) { tsr_online_cancel(); back_to_menu(); }
        break;
    case UI_NOTICE:
        if ((int32_t)(s_ui_frame - s_notice_until) >= 0 || (pressed & (BTN_CROSS | BTN_CIRCLE))) back_to_menu();
        break;
    }
    if (s_wait_release) {
        if ((uint16_t)~now & (BTN_CROSS | BTN_CIRCLE | BTN_SQUARE | BTN_TRIANGLE | BTN_SELECT | BTN_START)) block = 1;
        else s_wait_release = 0;
    }
    if (block) {
        pads[0].buttons = 0xFFFFu;
        pads[0].lx = pads[0].ly = pads[0].rx = pads[0].ry = 0x80u;
        pads[1].buttons = 0xFFFFu;
    }
    if (s_inject_n > 0) {
        pads[0].buttons = (uint16_t)~s_inject;
        s_inject_n--;
        block = 1;
    }
    return block;
}

/* A text of ours for the drawer, in the game's own text buffer: the
 * collectibles counter and the level select build their texts there right
 * before drawing them, so it is free between those calls. (The mod memory
 * was not usable: a drawer reading its text there stopped the function
 * hooks.) */
#define TEXT_BUFFER 0x800DAF98u
static uint32_t guest_text(const char* s) {
    uint32_t i = 0;
    for (; s[i] && i < 47; i++) psx_mod_write_byte(TEXT_BUFFER + i, (uint8_t)s[i]);
    psx_mod_write_byte(TEXT_BUFFER + i, 0);
    return TEXT_BUFFER;
}

uint32_t tsr_guest_text(const char* s) { return guest_text(s); }

/* Draw one more text with the game's drawer, with the arguments of the
 * drawer call being made now (a3 and the four stack words) at x, y. */
/* Our own lines (the hint, the waiting text): the arguments of a menu
 * label's drawer call are kept, and the lines are drawn with them at the
 * start of the next frame (0x800723A0), from a stack frame of our own --
 * never from inside the drawer's own call. */
#define FRAME_START_FN 0x800723A0u
typedef struct { char text[48]; int16_t x, y; uint32_t as_ra, a3, args[4]; int8_t arrow, shared; } ExtraLine;   /* each with its call's font and args; arrow: +1 up, -1 down */
static ExtraLine s_lines[6];
static int s_nlines;
static uint32_t s_lines_frame;   /* s_ui_frame they were set in */
/* Once the PCs share the game, only a line all of them draw alike (from the
 * game's own state: its language and its main menu) -- the disconnect hint.
 * The lines a frame queued are drawn at the next frame's start: a rollback
 * puts back the ones queued before the boundary it returns to. */
static int s_shared_line;
#define LINES_RING 64
static struct { int n; ExtraLine l[2]; } s_lines_ring[LINES_RING];

static void queue_line_as(struct CPUState* cpu, const char* text, int x, int y, uint32_t as_ra) {
    if (s_nlines >= 6) return;
    if (s_state == ST_PLAY ? !s_shared_line : (s_state != ST_OFF && s_state != ST_WAIT && s_state != ST_DEAD && !waiting_host())) return;
    ExtraLine* l = &s_lines[s_nlines++];
    snprintf(l->text, sizeof l->text, "%s", text);
    l->x = (int16_t)x; l->y = (int16_t)y;
    l->as_ra = as_ra;
    l->arrow = 0;
    l->shared = (int8_t)s_shared_line;
    l->a3 = cpu->gpr[7];
    for (int i = 0; i < 4; i++) l->args[i] = psx_mod_read_word(cpu->gpr[29] + 16u + 4u * (uint32_t)i);
    s_lines_frame = s_ui_frame;
}
static void queue_line(struct CPUState* cpu, const char* text, int x, int y) { queue_line_as(cpu, text, x, y, 0u); }
/* a small arrow at x, y (its middle), part of the prompt part as_ra: an
 * empty line of that part, the arrow drawn right after it (so the
 * widescreen plugin places it with the part) */
static void queue_arrow(struct CPUState* cpu, int x, int y, int dir, uint32_t as_ra) {
    const int n = s_nlines;
    queue_line_as(cpu, "", x, y, as_ra);
    if (s_nlines > n) s_lines[n].arrow = (int8_t)dir;
}

/* A flat triangle (POLY_F3) in the frame's packets, linked where the text
 * drawer links its glyphs (gp+3996, else the frame's buffer + 704). */
static void draw_arrow(struct CPUState* cpu, int cx, int cy, int dir) {
    const uint32_t a = psx_mod_read_word(0x800A9F4Cu), lim = psx_mod_read_word(0x800A9DF8u);
    uint32_t slot = psx_mod_read_word(0x800A9DECu);   /* gp+3996 here (gp offsets differ by version: absolute, so the sync maps it) */
    if (a < 0x80000000u || a + 20u >= lim) return;
    if (!slot) slot = psx_mod_read_word(0x800A9E34u) + 704u;
    if (slot < 0x80000000u || slot >= 0x80200000u) return;
    const int hw = 6, hh = 4;
    const int ty = cy - dir * hh, by = cy + dir * hh;   /* tip, base */
    psx_mod_write_word(a + 4u, 0x2040E040u);   /* POLY_F3, the labels' green */
    psx_mod_write_word(a + 8u, ((uint32_t)(uint16_t)ty << 16) | (uint16_t)cx);
    psx_mod_write_word(a + 12u, ((uint32_t)(uint16_t)by << 16) | (uint16_t)(cx - hw));
    psx_mod_write_word(a + 16u, ((uint32_t)(uint16_t)by << 16) | (uint16_t)(cx + hw));
    const uint32_t head = psx_mod_read_word(slot);
    psx_mod_write_word(a, (4u << 24) | (head & 0x00FFFFFFu));
    psx_mod_write_word(slot, (head & 0xFF000000u) | (a & 0x00FFFFFFu));
    psx_mod_write_word(0x800A9F4Cu, a + 20u);
}

static void draw_lines(struct CPUState* cpu) {
    const int n = s_nlines;
    s_nlines = 0;
    if (!n) return;
    /* once the PCs share the game, only the lines queued by the last frame
     * (all PCs draw them alike); else not those of an earlier screen */
    if (s_state == ST_PLAY ? !s_lines[0].shared : s_ui_frame - s_lines_frame > 4u) return;
    if (s_state != ST_OFF && s_state != ST_WAIT && s_state != ST_DEAD && s_state != ST_PLAY && !waiting_host()) return;
    uint32_t gpr[32], hi = cpu->hi, lo = cpu->lo;
    memcpy(gpr, cpu->gpr, sizeof gpr);
    for (int k = 0; k < n; k++) {
        const uint32_t str = guest_text(s_lines[k].text);
        if (!str) break;
        const uint32_t sp = gpr[29] - 64u;   /* a frame of ours under the caller's */
        for (int i = 0; i < 4; i++) psx_mod_write_word(sp + 16u + 4u * (uint32_t)i, s_lines[k].args[i]);
        cpu->gpr[29] = sp;
        cpu->gpr[4] = str;
        cpu->gpr[5] = (uint32_t)(int32_t)s_lines[k].x;
        cpu->gpr[6] = (uint32_t)(int32_t)s_lines[k].y;
        cpu->gpr[7] = s_lines[k].a3;
        cpu->gpr[31] = gpr[31];
        cpu->pc = 0;
        s_in_text = 1;
        /* placed by the widescreen plugin as that part of the menu prompt
         * (anchored to the screen edge with it) */
        { extern uint32_t g_tsr_ui_ra_override; g_tsr_ui_ra_override = s_lines[k].as_ra; }
        psx_dispatch_call(cpu, TEXT_FN, gpr[31]);
        { extern uint32_t g_tsr_ui_ra_override; g_tsr_ui_ra_override = 0; }
        s_in_text = 0;
        if (g_psx_call_bail || cpu->pc != 0) return;   /* the guest went elsewhere: let it */
        memcpy(cpu->gpr, gpr, sizeof gpr);
        if (s_lines[k].arrow) draw_arrow(cpu, s_lines[k].x, s_lines[k].y, s_lines[k].arrow);
        cpu->hi = hi; cpu->lo = lo;
    }
}

/* The battle levels' row of targets (the faces of the karts to catch): drawn
 * by the HUD's faces routine 0x80038364 from the table at 0x800DCA70 (0x14
 * bytes per kart, x and y halfwords first). Its line is y 207 (0xCF) on one
 * player's screen and 128 (0x80, between the views) on the split screen, so
 * online, each PC showing its own view full screen, it stayed in the middle.
 * The routine draws it straight into the frame's packets (no point after it
 * to move them), so here the rows' y move to the one-player line just for
 * the routine and are put back when the next frame starts: the game's own
 * values are the same on both PCs. */
#define FACES_FN     0x80038364u
#define FACES_TABLE  0x800DCA70u
#define GAME_MODE    0x800A9DD4u   /* halfword, 7 in the battle levels */
#define KART_COUNT   0x800A9E90u   /* byte */
#define FACES_SHIFT_Y (0xCF - 0x80)   /* the one-player line less the split screen's */
#define FACES_SHIFT  FACES_SHIFT_Y
/* The results show the faces as a stair (y 0x60 + 63 * rank / (n - 1), the
 * same on every screen: left where it is); the row has them all on one line.
 * (The halfword 0x800A9CF2 once told the results, but a race before the
 * battle leaves it set: the row stayed in the middle.) */
static int faces_online_battle(void) {
    return tsr_online_local_view() >= 0 && (int16_t)psx_mod_read_half(GAME_MODE) == 7;
}
static int16_t s_faces_y[8];
static int s_faces_n;
static void faces_restore(void) {
    for (int i = 0; i < s_faces_n; ++i) {
        const uint32_t a = FACES_TABLE + 0x14u * (uint32_t)i + 2u;
        if ((int16_t)psx_mod_read_half(a) == (int16_t)(s_faces_y[i] + FACES_SHIFT))
            psx_mod_write_half(a, (uint16_t)s_faces_y[i]);
    }
    s_faces_n = 0;
}
static void faces_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    faces_restore();
    if (!faces_online_battle()) return;
    int n = (int)(int8_t)psx_mod_read_byte(KART_COUNT);
    if (n > 8) n = 8;
    for (int i = 1; i < n; ++i)   /* not one line: the results' stair */
        if (psx_mod_read_half(FACES_TABLE + 0x14u * (uint32_t)i + 2u) != psx_mod_read_half(FACES_TABLE + 2u)) return;
    for (int i = 0; i < n; ++i) {
        const uint32_t a = FACES_TABLE + 0x14u * (uint32_t)i + 2u;
        s_faces_y[i] = (int16_t)psx_mod_read_half(a);
        if (s_faces_y[i] >= 0xA0) { s_faces_y[i] = -0x4000; continue; }   /* already moved (a rolled-back frame's) */
        psx_mod_write_half(a, (uint16_t)(s_faces_y[i] + FACES_SHIFT));
    }
    s_faces_n = n < 0 ? 0 : n;
}

void tsr_online_humans_update(void);   /* players 3-4 (below) */
/* Test cheat (TSR_DEV_FINISH=1): Ctrl+End ends the race at once, every kart
 * still racing finishing in kart order after those already in (the game's
 * own finish marks: +0x316 finished, +0x301, +0x312 position, +0x317 bit 0
 * the game's driver; no finish time). */
static int s_dev_all_win;      /* test cheat Ctrl+Home: every kart shown first */
static uint32_t s_dev_rot;     /* Ctrl+End: the winner moves to the next kart each race */
static int xp_players(void);
static void dev_finish_race(void) {
    static int on = -1, held;
    if (on < 0) on = env_on("TSR_DEV_FINISH");
    if (!on) return;
    const int ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const int end = ctrl && (GetAsyncKeyState(VK_END) & 0x8000) != 0;
    const int all = ctrl && (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;   /* Ctrl+Home: every kart first */
    const int down = end || all;
    const int press = down && !held;
    held = down;
    if (!press) return;
    s_dev_all_win = all;
    const uint32_t n = psx_mod_read_byte(0x800A9E90u);
    if (n < 1u || n > 8u) return;
    uint32_t pos = 0;
    for (uint32_t q = 0; q < n; ++q)
        if (psx_mod_read_byte(0x800C1478u + 812u * q + 0x316u)) ++pos;
    for (uint32_t q = 0; q < n; ++q) {
        const uint32_t k = 0x800C1478u + 812u * q;
        if (psx_mod_read_byte(k + 0x316u)) continue;
        psx_mod_write_byte(k + 0x316u, 1u);
        psx_mod_write_byte(k + 0x301u, 1u);
        psx_mod_write_byte(k + 0x312u, all ? 1u : (uint8_t)(1u + (q + s_dev_rot) % n));
        psx_mod_write_byte(k + 0x317u, (uint8_t)(psx_mod_read_byte(k + 0x317u) | 1u));
    }
    if (!all) s_dev_rot = (s_dev_rot + n - 1u) % n;
    (void)pos;
    fprintf(stdout, "TSR DEV: race finished (%u karts)\n", n);
    fflush(stdout);
}

static void online_frame_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    dev_finish_race();
    {   /* players 3-4's karts at the GO: the game gives its own drivers'
         * karts (+0x317 bit 0, which players 3-4's karts have: their buttons
         * come through the driver, xp_ai_hook) a start boost by chance,
         * 0x800617B8 (1 in 8: +0x2B4 = 25 or 50, the kart accelerating by
         * itself while it runs, 0x80068374). A player's own boost (pressed in
         * the countdown, 0x80067B18) sets +0x327 with it: the game's one,
         * without, taken back on the GO's frame */
        static int32_t s_cd_prev;
        const int32_t cd = (int32_t)psx_mod_read_word(0x800A9D18u);
        if (s_cd_prev > 0 && cd == 0 && psx_mod_read_word(0x800AA00Cu) - 18u >= 2u)
            for (uint32_t kk = 0; kk < 2u && (int)kk < xp_players(); ++kk) {
                const uint32_t k2 = 0x800C1478u + 812u * (2u + kk);
                if (psx_mod_read_half(k2 + 0x2B4u) && !psx_mod_read_byte(k2 + 0x327u)) {
                    fprintf(stdout, "TSR XP: kart %u: the game's start boost (%d) taken back\n", 2u + kk,
                            (int16_t)psx_mod_read_half(k2 + 0x2B4u));
                    fflush(stdout);
                    psx_mod_write_half(k2 + 0x2B4u, 0);
                }
            }
        s_cd_prev = cd;
    }
    {   /* players 3-4's karts before the start's countdown window (0x800A9D18
         * counts down to the GO; the start boost is pressed under 26): a turbo
         * still running at the last race's end (+0x2B4: the kart accelerates
         * by itself while it runs, 0x80068374) and the boost's press flag
         * (+0x327) are kept by the game into the next race; cleared */
        const int32_t cd = (int32_t)psx_mod_read_word(0x800A9D18u);
        if (cd > 25 && psx_mod_read_word(0x800AA00Cu) - 18u >= 2u)
            for (uint32_t kk = 0; kk < 2u && (int)kk < xp_players(); ++kk) {
                const uint32_t k2 = 0x800C1478u + 812u * (2u + kk);
                if (psx_mod_read_half(k2 + 0x2B4u) || psx_mod_read_byte(k2 + 0x327u)) {
                    fprintf(stdout, "TSR XP: kart %u before the start: turbo %d boost flag %d cleared (countdown %d)\n", 2u + kk,
                            (int16_t)psx_mod_read_half(k2 + 0x2B4u), psx_mod_read_byte(k2 + 0x327u), cd);
                    fflush(stdout);
                    psx_mod_write_half(k2 + 0x2B4u, 0);
                    psx_mod_write_byte(k2 + 0x327u, 0);
                }
            }
    }
    {   /* players 3-4's karts put on the grid: the buttons they kept cleared */
        static int32_t px[2], pz[2];
        for (uint32_t kk = 0; kk < 2u; ++kk) {
            const uint32_t k2 = 0x800C1478u + 812u * (2u + kk);
            const int32_t x = (int32_t)psx_mod_read_word(k2 + 32u), z = (int32_t)psx_mod_read_word(k2 + 40u);
            if ((x - px[kk] >= 100000 || x - px[kk] <= -100000 || z - pz[kk] >= 100000 || z - pz[kk] <= -100000) &&
                xp_players() > (int)kk) {
                psx_mod_write_word(k2 + 0x2A0u, 0);
            }
            px[kk] = x; pz[kk] = z;
        }
    }
    faces_restore();
    tsr_online_humans_update();
    draw_lines(cpu);
}

/* The text drawer's entry, before it runs. Returns 1 when the element is
 * not to be drawn (the drawer is then skipped). */
/* The battle levels' markers over the other karts (the face of each one
 * to catch, 0x8007A0xx): the text drawer is called at the kart's position
 * projected by 0x80052D54 into the view being drawn (byte 0x800A9EC4: its
 * centre from VIEW_TABLE), in the whole screen's environment, so the view
 * moved full screen online (tsr_online_list_hook) left them where they were
 * on the split screen: a row across the middle, the other view's too. Here
 * this PC's view's markers move with it, the other view's are put off
 * screen. Only the packets change (not read back, not in the checksum). */
#define RA_KART_MARKER 0x8007A934u
#define MARKER_VIEW    0x800A9EC4u
#define VIEW_TABLE     0x800A97DCu
static void kart_marker_place(struct CPUState* cpu) {
    const int view = tsr_online_local_view();
    if (view < 0) return;
    const int drawn = (int)psx_mod_read_byte(MARKER_VIEW);
    if (drawn != view) { cpu->gpr[6] = (uint32_t)-1024; return; }
    const uint32_t mine = psx_mod_read_word(VIEW_TABLE + 4u * (uint32_t)view);
    const uint32_t other = psx_mod_read_word(VIEW_TABLE + 4u * (uint32_t)(view ^ 1));
    if ((mine >> 24) != 0x80u || (other >> 24) != 0x80u) return;
    const int bottom = (int16_t)psx_mod_read_half(mine + 6u), o_bottom = (int16_t)psx_mod_read_half(other + 6u);
    const int cy = (int16_t)psx_mod_read_half(mine + 10u);
    const int screen_bottom = bottom > o_bottom ? bottom : o_bottom;
    cpu->gpr[6] = (uint32_t)((int32_t)cpu->gpr[6] + (screen_bottom + 1) / 2 - cy);
}

static void xp_prompt_note(struct CPUState* cpu, uint32_t ra);   /* players 3-4 (below) */

/* Local 3-4 players: the race's marker (arrow and "1st" over a kart, made
 * for two players) is drawn over the leader only (kart byte +0x312, the
 * race position, == 1). While the quarters' views are drawn every human
 * kart is made first, then given its own position in the marker's text
 * ("1 ." with the position's digit). Put back before the HUD. */
#define XP_KART_RANK 0x312u
static uint8_t s_rank[8];
static int s_rank_n;           /* karts made first (0: none) */
static uint32_t s_rank_str;    /* the marker's text changed: its address */
static uint8_t s_rank_chr;
static void xp_ranks_fake(void) {
    if (s_rank_n) return;
    int n = (int)psx_mod_read_byte(0x800AA0C0u), karts = (int)psx_mod_read_byte(0x800A9E90u);
    if (n > karts) n = karts;
    if (n < 1 || n > 8) return;
    for (int q = 0; q < n; ++q) {
        const uint32_t a = 0x800C1478u + 812u * (uint32_t)q + XP_KART_RANK;
        s_rank[q] = psx_mod_read_byte(a);
        /* a kart past the line keeps its own (the race's end messages) */
        if (s_dev_all_win || !psx_mod_read_byte(0x800C1478u + 812u * (uint32_t)q + 0x316u)) psx_mod_write_byte(a, 1u);
    }
    s_rank_n = n;
}
static void sketch_move_packet(uint32_t p, uint32_t words, int dx, int dy);
/* The text drawer drops text left of 0 or right of 512 (the 4:3 screen):
 * the marker's text is drawn at x 200, its packets then moved where it goes. */
static uint32_t s_rank_txt_start;
static int s_rank_txt_dx;
static void xp_rank_text_restore(void) {
    if (s_rank_str) { psx_mod_write_byte(s_rank_str, s_rank_chr); s_rank_str = 0; }
    if (s_rank_txt_start) {
        const uint32_t end = psx_mod_read_word(0x800A9F4Cu);
        if (end > s_rank_txt_start && end - s_rank_txt_start < 0x1000u)
            for (uint32_t p = s_rank_txt_start; p < end;) {
                const uint32_t tag = psx_mod_read_word(p);
                sketch_move_packet(p + 4u, tag >> 24, s_rank_txt_dx, 0);
                p += 4u + 4u * (tag >> 24);
            }
        s_rank_txt_start = 0;
    }
}
/* the widescreen plugin, before a particle is drawn (the winner's stars come
 * right after the markers: not moved with the last marker's text) */
void tsr_rank_text_flush(void) { xp_rank_text_restore(); }
static void xp_ranks_restore(void) {
    xp_rank_text_restore();
    for (int q = 0; q < s_rank_n; ++q)
        psx_mod_write_byte(0x800C1478u + 812u * (uint32_t)q + XP_KART_RANK, s_rank[q]);
    s_rank_n = 0;
}
static int xp_rank_text(struct CPUState* cpu) {
    xp_rank_text_restore();
    if (!s_rank_n) return 0;
    const uint32_t kart = cpu->gpr[16] - 694u;   /* the caller's s0: kart + 694 */
    if (kart < 0x800C1478u || (kart - 0x800C1478u) % 812u) return 0;
    const uint32_t q = (kart - 0x800C1478u) / 812u;
    if (q >= (uint32_t)s_rank_n) return 0;
    const uint32_t str = cpu->gpr[4];
    if ((str >> 24) != 0x80u) return 0;
    const uint8_t c = psx_mod_read_byte(str);
    if (c < '1' || c > '9' || s_rank[q] < 1u || s_rank[q] > 9u) return 0;
    {   /* off its view (the view table entry the projection set: the
         * quarter), as its arrow (0x80079544): not drawn */
        const uint32_t e = psx_mod_read_word(0x800A97DCu + 4u * (uint32_t)(psx_mod_read_byte(0x800A9EC4u) & 1u));
        if ((e >> 24) == 0x80u) {
            const int m = (int)psx_mod_widescreen_x_margin();
            int x0 = (int16_t)psx_mod_read_half(e), x1 = (int16_t)psx_mod_read_half(e + 4u);
            const int y0 = (int16_t)psx_mod_read_half(e + 2u), y1 = (int16_t)psx_mod_read_half(e + 6u);
            if (m > 0 && x0 == 0) x0 = -m;
            if (m > 0 && x1 == 511) x1 = 511 + m;
            const int x = (int)(int16_t)cpu->gpr[5], y = (int)(int16_t)cpu->gpr[6];
            if (x + 8 < x0 || x - 8 > x1 || y + 11 < y0 || y - 3 > y1) return 1;
        }
    }
    s_rank_str = str; s_rank_chr = c;
    psx_mod_write_byte(str, (uint8_t)('0' + s_rank[q]));
    const int x = (int)(int16_t)cpu->gpr[5];
    if (x < 16 || x > 440) {
        s_rank_txt_dx = x - 200;
        cpu->gpr[5] = 200u;
        s_rank_txt_start = psx_mod_read_word(0x800A9F4Cu);
    }
    return 0;
}

static int online_text_entry(struct CPUState* cpu) {
    if (s_in_text) return 0;
    if (cpu->pc != 0) return 0;   /* the drawer resuming inside itself, not a new call */
    const uint32_t ra = cpu->gpr[31];
    if (ra == RA_KART_MARKER) { if (xp_rank_text(cpu)) return 1; kart_marker_place(cpu); return 0; }
    if (ra == RA_NUMBER || (ra >= RA_LBL_BOTTOM && ra <= RA_GLY_LEFT)) xp_prompt_note(cpu, ra);
    if (ra < RA_LBL_BOTTOM || ra > RA_GLY_LEFT) return 0;
    if (ra == RA_LBL_BOTTOM && cpu->gpr[4] == psx_mod_read_word(ROW_1PLAYER + 4u * (uint32_t)ui_lang()))
        s_menu_seen = s_ui_frame;
    if (ra == RA_LBL_BOTTOM) { void xp_text_args_take(struct CPUState* cpu); xp_text_args_take(cpu); }   /* players 3-4's lines */
    const int status = tsr_online_status();
    const int online = status == TSR_ONLINE_PLAYING || status == TSR_ONLINE_STARTING;
    const int x = (int)(int16_t)cpu->gpr[5], y = (int)(int16_t)cpu->gpr[6];
    if (waiting_host()) {   /* joined: until the host starts */
        static uint32_t s_drawn;
        if (ra == RA_LBL_BOTTOM && s_drawn != s_ui_frame) {
            s_drawn = s_ui_frame;
            char cancel[48];
            snprintf(cancel, sizeof cancel, "x %s", ui_text(T_CANCEL));
            queue_line(cpu, ui_text(T_WAITHOST), 256, 16);
            queue_line(cpu, cancel, 256, 32);
        }
        return 0;
    }
    if (s_ui == UI_HOSTING || s_ui == UI_JOINING || s_ui == UI_NOTICE) {
        /* waiting, connecting, a notice: two lines at the bottom of the
         * screen (on the character select or still the main menu), once a
         * frame, under the first prompt drawn */
        static uint32_t s_drawn;
        if (ra == RA_LBL_BOTTOM && s_drawn != s_ui_frame) {
            s_drawn = s_ui_frame;
            const int text = s_ui == UI_HOSTING ? T_WAITING : s_ui == UI_NOTICE ? s_notice_text
                           : s_window_open ? T_SEARCH : T_CONNECTING;
            char cancel[48];
            snprintf(cancel, sizeof cancel, "x %s", ui_text(s_ui == UI_NOTICE ? T_BACK : T_CANCEL));
            char line[64];
            const int here = players_here();
            if (text == T_SETTINGS) snprintf(line, sizeof line, "%s %s", ui_text(text), s_mismatch);
            else if (text == T_WAITING && here >= 2) snprintf(line, sizeof line, "%s %d/4", ui_text(text), here);
            else snprintf(line, sizeof line, "%s", ui_text(text));
            if (text == T_WAITING && here >= 2)   /* players here: Start plays */
                snprintf(cancel, sizeof cancel, "START %s   x %s", ui_text(T_PLAY), ui_text(T_CANCEL));
            queue_line(cpu, line, 256, 16);
            queue_line(cpu, cancel, 256, 32);
        }
        return 0;
    }
    if (s_state == ST_PLAY && status == TSR_ONLINE_PLAYING) {
        /* the main menu while online, the same on every PC: a line to leave
         * (Select), and the session's players in "N PLAYERS" (no arrows:
         * players 3-4 here only offline) */
        if (ra == RA_LBL_BOTTOM && cpu->gpr[4] == psx_mod_read_word(ROW_1PLAYER + 4u * (uint32_t)ui_lang())) {
            s_shared_line = 1;
            queue_line_as(cpu, ui_text(T_LEAVE), x, y + 16, RA_LBL_BOTTOM);
            s_shared_line = 0;
        }
        if (ra == RA_LBL_RIGHT && s_slots != 2 && cpu->gpr[4] == psx_mod_read_word(ROW_2PLAYERS + 4u * (uint32_t)ui_lang())) {
            char t[32]; int n = 0;
            for (; n < 31; ++n) { const uint8_t c = psx_mod_read_byte(cpu->gpr[4] + (uint32_t)n); if (!c) break; t[n] = (char)c; }
            t[n] = 0;
            if (t[0] == '2') t[0] = (char)('0' + s_slots);
            cpu->gpr[4] = guest_text(t);
        }
        return 0;
    }
    if (!main_menu_shown()) return 0;
    switch (s_ui) {
    case UI_IDLE:
        /* the main menu as it is, one line more under it */
        if (ra == RA_LBL_BOTTOM && !online) queue_line_as(cpu, ui_text(T_SELECT), x, y + 16, RA_LBL_BOTTOM);
        if (ra == RA_LBL_RIGHT && !online && cpu->gpr[4] == psx_mod_read_word(ROW_2PLAYERS + 4u * (uint32_t)ui_lang())) {
            /* "N PLAYERS", an arrow over the number up to 4, one under it down to 2 */
            if (s_local_n != 2) {
                char t[32]; int n = 0;
                for (; n < 31; ++n) { const uint8_t c = psx_mod_read_byte(cpu->gpr[4] + (uint32_t)n); if (!c) break; t[n] = (char)c; }
                t[n] = 0;
                if (t[0] == '2') t[0] = (char)('0' + s_local_n);
                cpu->gpr[4] = guest_text(t);
            }
            if (s_local_n < 4) queue_arrow(cpu, x + 6, y - 12, 1, RA_LBL_RIGHT);
            if (s_local_n > 2) queue_arrow(cpu, x + 6, y + 14, -1, RA_LBL_RIGHT);
        }
        return 0;
    case UI_MENU:   /* the online prompt in place of the main menu's */
        switch (ra) {
        case RA_LBL_LEFT: cpu->gpr[4] = guest_text(ui_text(T_HOST)); return 0;
        case RA_LBL_RIGHT: cpu->gpr[4] = guest_text(ui_text(T_JOIN)); return 0;
        case RA_LBL_BOTTOM: cpu->gpr[4] = guest_text(ui_text(T_BACK)); return 0;
        case RA_LBL_TOP: cpu->gpr[4] = guest_text("ONLINE"); return 0;
        case RA_GLY_TOP: return 1;
        default: return 0;
        }
    default:
        return 0;
    }
}

#if defined(_WIN32)
/* ---- the join window ------------------------------------------------------ */
enum { ID_LIST = 101, ID_ADDR, ID_PORT, ID_JOIN, ID_CANCEL, ID_TIMER };
static HWND s_list, s_addr_edit, s_port_edit;
static TsrOnlineRoom s_shown[16];
static int s_shown_n = -1;

static void list_refresh(void) {
    TsrOnlineRoom rooms[16];
    memset(rooms, 0, sizeof rooms);
    const int n = tsr_online_search_poll(rooms, 16);
    if (n == s_shown_n && !memcmp(rooms, s_shown, sizeof(TsrOnlineRoom) * (size_t)n)) return;
    const int sel = (int)SendMessageA(s_list, LB_GETCURSEL, 0, 0);
    SendMessageA(s_list, LB_RESETCONTENT, 0, 0);
    for (int i = 0; i < n; i++) {
        char line[128];
        snprintf(line, sizeof line, "%s   (%s:%d)", rooms[i].name, rooms[i].addr, rooms[i].port);
        SendMessageA(s_list, LB_ADDSTRING, 0, (LPARAM)line);
    }
    if (sel >= 0 && sel < n) SendMessageA(s_list, LB_SETCURSEL, (WPARAM)sel, 0);
    memcpy(s_shown, rooms, sizeof rooms);
    s_shown_n = n;
}

static LRESULT CALLBACK join_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER:
        list_refresh();
        return 0;
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == ID_LIST && HIWORD(wp) == LBN_SELCHANGE) {
            const int i = (int)SendMessageA(s_list, LB_GETCURSEL, 0, 0);
            if (i >= 0 && i < s_shown_n) {
                char port[16];
                snprintf(port, sizeof port, "%d", s_shown[i].port);
                SetWindowTextA(s_addr_edit, s_shown[i].addr);
                SetWindowTextA(s_port_edit, port);
            }
            return 0;
        }
        if (id == ID_JOIN || id == IDOK || (id == ID_LIST && HIWORD(wp) == LBN_DBLCLK)) {
            if (id == ID_LIST) SendMessageA(w, WM_COMMAND, MAKEWPARAM(ID_LIST, LBN_SELCHANGE), 0);
            char addr[64], port[16];
            GetWindowTextA(s_addr_edit, addr, sizeof addr);
            GetWindowTextA(s_port_edit, port, sizeof port);
            char* a = addr;
            while (*a == ' ') a++;
            if (!*a) { SetFocus(s_addr_edit); return 0; }
            tsr_online_join(a, atoi(port) > 0 ? atoi(port) : TSR_ONLINE_PORT);
            DestroyWindow(w);
            return 0;
        }
        if (id == ID_CANCEL || id == IDCANCEL) { DestroyWindow(w); return 0; }
        break;
    }
    case WM_CLOSE:
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        KillTimer(w, ID_TIMER);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(w, msg, wp, lp);
}

static DWORD WINAPI join_window_thread(LPVOID arg) {
    (void)arg;
    const int it = ui_lang() == 3;
    const char* title = it ? "Toy Story Racer - Unisciti a una partita online" : "Toy Story Racer - Join an online game";
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = join_proc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = "TsrOnlineJoin";
    RegisterClassA(&wc);   /* fails harmlessly the second time */
    RECT r = { 0, 0, 460, 330 };
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRect(&r, style, FALSE);
    const int ww = r.right - r.left, wh = r.bottom - r.top;
    HWND w = CreateWindowExA(WS_EX_TOPMOST, "TsrOnlineJoin", title, style,
                             (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2,
                             ww, wh, NULL, NULL, wc.hInstance, NULL);
    if (!w) { s_window_open = 0; return 0; }
    HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HWND c;
#define CTL(cls, text, st, x, y, cw, ch, id) \
    (c = CreateWindowExA(0, cls, text, WS_CHILD | WS_VISIBLE | (st), x, y, cw, ch, w, (HMENU)(INT_PTR)(id), wc.hInstance, NULL), \
     SendMessageA(c, WM_SETFONT, (WPARAM)font, TRUE), c)
    CTL("STATIC", it ? "Stanze trovate sulle reti di questo PC (LAN, Radmin, Hamachi...):"
                     : "Rooms found on this PC's networks (LAN, Radmin, Hamachi...):", 0, 12, 10, 436, 18, 0);
    s_list = CTL("LISTBOX", "", WS_BORDER | WS_VSCROLL | LBS_NOTIFY | WS_TABSTOP, 12, 30, 436, 150, ID_LIST);
    CTL("STATIC", it ? "Oppure scrivi l'indirizzo IP dell'host e la porta:"
                     : "Or type the host's IP address and port:", 0, 12, 192, 436, 18, 0);
    CTL("STATIC", it ? "Indirizzo IP:" : "IP address:", 0, 12, 216, 90, 18, 0);
    s_addr_edit = CTL("EDIT", "", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 104, 213, 200, 22, ID_ADDR);
    CTL("STATIC", it ? "Porta:" : "Port:", 0, 316, 216, 40, 18, 0);
    char port[16];
    snprintf(port, sizeof port, "%d", TSR_ONLINE_PORT);
    s_port_edit = CTL("EDIT", port, WS_BORDER | ES_NUMBER | WS_TABSTOP, 358, 213, 90, 22, ID_PORT);
    CTL("STATIC", it ? "Chi fa da host deve aprire questa porta (TCP e UDP) sul router; con Radmin non serve."
                     : "The host must open this port (TCP and UDP) on the router; not needed with Radmin.", 0, 12, 244, 436, 30, 0);
    CTL("BUTTON", it ? "Entra" : "Join", BS_DEFPUSHBUTTON | WS_TABSTOP, 238, 284, 100, 30, ID_JOIN);
    CTL("BUTTON", it ? "Annulla" : "Cancel", BS_PUSHBUTTON | WS_TABSTOP, 348, 284, 100, 30, ID_CANCEL);
#undef CTL
    s_shown_n = -1;
    tsr_online_search_start();
    list_refresh();
    SetTimer(w, ID_TIMER, 500, NULL);
    ShowWindow(w, SW_SHOW);
    SetForegroundWindow(w);
    SetFocus(s_list);
    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        if (IsDialogMessageA(w, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    tsr_online_search_stop();
    s_window_open = 0;
    return 0;
}
#endif

#if defined(_WIN32)
/* one player's last UDP_FRAMES frames of buttons, to one PC */
static void udp_send_slot(Peer* to, int slot) {
    const uint32_t newest1 = slot == s_slot ? s_last_sent + 1u : s_newest[slot];
    if (!newest1) return;
    UdpPads u;
    memset(&u, 0, sizeof u);
    u.magic = UDP_MAGIC;
    u.slot = PAD_TAG(slot);
    u.newest = newest1 - 1u;
    u.sent_ms = GetTickCount();
    u.echo_ms = to->peer_ms;
    u.hold_ms = to->peer_ms ? GetTickCount() - to->peer_ms_at : 0;
    /* rollback play: how far this PC runs past the confirmed frames (x16),
     * so the one further ahead can let the others catch up */
    u.ask_lead = s_rb ? (0x80000000u | (uint32_t)(s_rb_ahead_avg * 16.0f)) : (uint32_t)s_loss_bonus;
    for (int i = 0; i < UDP_FRAMES; ++i) {
        const uint32_t fr = u.newest - (uint32_t)(UDP_FRAMES - 1 - i);
        if ((int32_t)fr < 0 || s_have[slot][fr % RING] != fr + 1) continue;
        u.pad[i] = s_pad[slot][fr % RING];
        u.have |= 1u << i;
    }
    sendto(s_udp, (const char*)&u, sizeof u, 0, (const struct sockaddr*)&to->udp, sizeof to->udp);
}

/* this PC's buttons to the host; the host: every player's to every other */
static void udp_send(void) {
    if (s_udp == INVALID_SOCKET) return;
    for (int i = 0; i < s_npeers; ++i) {
        Peer* p = &s_peer[i];
        if (!p->udp_ok) continue;
        if (s_role == ROLE_JOIN) { udp_send_slot(p, s_slot); continue; }
        for (int s = 0; s < s_slots; ++s)
            if (s != p->slot) udp_send_slot(p, s);
    }
}

static void udp_pump(void) {
    if (s_udp == INVALID_SOCKET) return;
    for (;;) {
        UdpPads u;
        struct sockaddr_in from;
        int fl = sizeof from;
        const int n = recvfrom(s_udp, (char*)&u, sizeof u, 0, (struct sockaddr*)&from, &fl);
        if (n == SOCKET_ERROR) return;
        if (n != (int)sizeof u || u.magic != UDP_MAGIC || !tag_ok(u.slot)) continue;
        u.slot &= 0xFFu;
        {   /* test: a bad network (TSR_ONLINE_UDPDROP = percent of packets lost) */
            static int s_drop = -1;
            if (s_drop < 0) { const char* v = getenv("TSR_ONLINE_UDPDROP"); s_drop = v && v[0] ? atoi(v) : 0; }
            if (s_drop > 0 && rand() % 100 < s_drop) continue;
        }
        Peer* p;
        if (s_role == ROLE_HOST) {
            /* each player sends its own buttons; the first packet names its
             * address (through its router), which must be its TCP one */
            p = peer_of_slot((int)u.slot);
            if (!p || from.sin_addr.s_addr != p->ip) continue;
            p->udp = from;
            p->udp_ok = 1;
        } else {
            if (!s_npeers) continue;
            p = &s_peer[0];
            if (from.sin_addr.s_addr != p->ip) continue;
        }
        s_stat_udp++;
        if (u.ask_lead & 0x80000000u) p->ahead = (float)(u.ask_lead & 0xFFFFu) / 16.0f;
        else if (u.ask_lead <= 8u) p->bonus = (int)u.ask_lead;
        if (u.echo_ms) {   /* a round trip: now - our time - the time it waited there */
            const uint32_t rtt = GetTickCount() - u.echo_ms - u.hold_ms;
            if (rtt < 5000u && (float)rtt > s_rtt_est) s_rtt_est = (float)rtt;
        }
        if (u.sent_ms - p->peer_ms < 0x80000000u || !p->peer_ms) { p->peer_ms = u.sent_ms; p->peer_ms_at = GetTickCount(); }
        for (int i = 0; i < UDP_FRAMES; ++i) {
            if (!(u.have & (1u << i))) continue;
            const uint32_t fr = u.newest - (uint32_t)(UDP_FRAMES - 1 - i);
            if ((int32_t)fr < 0 || fr < (s_rb ? s_rb_confirmed : s_frame) || fr >= s_frame + RING - RB_WINDOW - 2) continue;
            remote_store((int)u.slot, fr, &u.pad[i]);
        }
    }
}

/* how many frames ahead this PC sends its buttons: half a round trip, plus
 * margin; up at once when the network gets slower, down slowly */
static void adapt_delay(void) {
    if (s_delay_fixed) { s_send_delay = s_delay; return; }
    s_rtt_est *= 0.995f;   /* the worst recent round trip, fading in ~10 s */
    if (s_loss_bonus > 0 && (int32_t)(GetTickCount() - s_loss_bonus_drop_at) >= 0) {
        s_loss_bonus--;
        s_loss_bonus_drop_at = GetTickCount() + 5000;
    }
    int peer_bonus = 0;
    for (int i = 0; i < s_npeers; ++i) if (s_peer[i].bonus > peer_bonus) peer_bonus = s_peer[i].bonus;
    int want = (int)((s_rtt_est * 0.5f + 10.0f) / (float)FRAME_MS + 0.999f) + 2 + peer_bonus;
    if (s_slots > 2) want += 1;   /* through the host: one hop more */
    if (want < MIN_DELAY) want = MIN_DELAY;
    if (want > MAX_DELAY) want = MAX_DELAY;
    if (want > s_send_delay) {
        s_send_delay = want;
        s_delay_drop_at = GetTickCount() + 3000;
    } else if (want < s_send_delay && (int32_t)(GetTickCount() - s_delay_drop_at) >= 0) {
        s_send_delay--;
        s_delay_drop_at = GetTickCount() + 3000;
    }
}

static double now_ms(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}

static void stats_tick(void) {
    s_stat_frames++;
    if (GetTickCount() - s_stat_start < 10000u) return;
    if (s_work_n)
        say("  this PC per frame (without waiting): average %.1f ms, worst %.1f ms, %u frames over 18 ms (60 Hz), %u over 21 ms (50 Hz)",
            s_work_sum / s_work_n, s_work_max, s_work_over18, s_work_over21);
    int peer_bonus = 0;
    for (int i = 0; i < s_npeers; ++i) if (s_peer[i].bonus > peer_bonus) peer_bonus = s_peer[i].bonus;
    say("last 10 s: %u frames, waited %u times (%u ms, longest %u ms), round trip %.0f ms, buttons %d frames late (others ask %d more), %u UDP packets",
        s_stat_frames, s_stat_waits, s_stat_wait_ms, s_stat_wait_max, s_rtt_est, s_send_delay, peer_bonus, s_stat_udp);
    s_stat_start = GetTickCount();
    s_stat_waits = s_stat_wait_ms = s_stat_wait_max = s_stat_udp = s_stat_frames = 0;
    s_work_sum = s_work_max = 0.0;
    s_work_n = s_work_over18 = s_work_over21 = 0;
}

/* wait for every other player's buttons of a frame (resending ours now and
 * then: another PC may be waiting for them, and a lost packet must not leave
 * both waiting); 0 when the session ended */
static int wait_remote(uint32_t frame) {
    DWORD t0 = GetTickCount(), alive_at = t0;
    size_t coming = 0;
    int resent = 0;
    while (!remote_ready(frame)) {
        if (!net_poll()) return 0;
        if (s_state_in) return 0;   /* the host sent the game again */
        if (s_role == ROLE_JOIN && s_npeers && s_peer[0].rx_len > coming) {   /* ... or it is arriving, slowly */
            coming = s_peer[0].rx_len;
            if (coming > 65536u) alive_at = GetTickCount();
        }
        if (remote_ready(frame)) break;
        if (GetTickCount() - alive_at > (s_role == ROLE_JOIN && s_slots > 2 ? 15000u : 10000u)) {
            int who = 0;
            for (int s = 0; s < s_slots; ++s) if (s != s_slot && !slot_ready(s, frame)) { who = s + 1; break; }
            char why[64];
            snprintf(why, sizeof why, "player %d stopped answering", who);
            close_all(1, why);
            return 0;
        }
        if (GetTickCount() - t0 >= (DWORD)(2 + 8 * resent)) { resent++; udp_send(); }
        Sleep(0);
    }
    return 1;
}
#endif

static void neutral(PSXModPad* p) {
    p->buttons = 0xFFFFu;
    p->lx = p->ly = p->rx = p->ry = 0x80u;
    p->analog = 0; p->connected = 1;
}

/* the machine went back: tick T holds the frames below T, frame T is next */
static void rb_loaded(uint32_t tick) {
    extern void tsr_native_scene_on_rollback(void);
    s_frame = tick;
    {   /* the lines queued before that boundary (online_pads keeps them) */
        const int n = s_lines_ring[tick % LINES_RING].n;
        s_nlines = n;
        for (int i = 0; i < n; ++i) s_lines[i] = s_lines_ring[tick % LINES_RING].l[i];
    }
    tsr_native_scene_on_rollback();
}

/* Everything the console's pad reply carries: the analog flag too (a guess
 * kept digital where the real pad was analog gives the game another pad type
 * and its pad buffers part, with no rollback to correct them). */
static int pad_same(const PSXModPad* a, const PSXModPad* b) {
    return a->buttons == b->buttons && a->lx == b->lx && a->ly == b->ly && a->rx == b->rx && a->ry == b->ry &&
           a->analog == b->analog;
}

static uint32_t rb_crc(void) {
    uint32_t h = 2166136261u;
    for (uint32_t a = 0x80010000u; a < CHECK_END; a += 4) {
        if (check_skips(a)) continue;
        h = (h ^ psx_mod_read_word(a)) * 16777619u;
    }
    return h;
}

/* the game's buttons of a frame: ports 1 and 2 for players 1 and 2, players
 * 3-4's kept for their karts (xp_buttons) */
#define XP_PADS 0x800AA0C4u   /* players 3-4's buttons this frame (game's form, 2 halfwords) */
static void frame_pads(PSXModPad pads[2], const PSXModPad* all) {
    pads[0] = all[0]; pads[0].connected = 1;
    pads[1] = all[1]; pads[1].connected = 1;
    /* players 3-4's go into game RAM the game does not use (beside the
     * human count 0x800AA0C0, checked unused), where the karts' driver hook
     * reads them: so a rollback's snapshots hold them as they hold the
     * ports' buttons, and a replayed frame drives with the same */
    for (int i = 0; i < 2; ++i) {
        const uint16_t b = 2 + i < s_slots ? (uint16_t)~all[2 + i].buttons : 0u;
        if (psx_mod_read_half(XP_PADS + 2u * (uint32_t)i) != b) psx_mod_write_half(XP_PADS + 2u * (uint32_t)i, b);
    }
}

#if defined(_WIN32)
/* Confirm the frames whose real buttons are all here and equal the ones
 * played; returns the first frame played with other buttons, or 0xFFFFFFFF. */
static uint32_t rb_confirm(void) {
    while (s_rb_confirmed < s_frame) {
        const uint32_t g = s_rb_confirmed;
        if (!remote_ready(g)) break;
        for (int s = 0; s < s_slots; ++s) {
            if (s == s_slot) continue;
            if (s_used_tag[g % RING] == g + 1 && !pad_same(&s_used[s][g % RING], &s_pad[s][g % RING])) return g;
        }
        for (int s = 0; s < s_slots; ++s)
            if (s != s_slot && g >= s_last_frame[s]) { s_last[s] = s_pad[s][g % RING]; s_last_frame[s] = g; }
        s_rb_confirmed++;
    }
    return 0xFFFFFFFFu;
}

#define SPLIT_SCREEN_AT 0x800A9D34u   /* byte, nonzero in two-player races */
static void rb_step(PSXModPad pads[2], PSXModPad mine) {
    if (s_frame == 0 && !psx_modrb_enabled()) {
        psx_modrb_enable(rb_loaded);
        s_rb_confirmed = 0;
        memset(s_used_tag, 0, sizeof s_used_tag);
        for (int s = 0; s < MAX_PLAYERS; ++s) { neutral(&s_last[s]); s_last_frame[s] = 0; }
        s_rb_rollbacks = s_rb_deepest = s_rb_stalls = s_rb_guessed = s_rb_slowed = 0;
        s_rb_ahead_avg = 0.0f;
        s_rb_dumped = 0;
        memset(s_rbc_mine_f, 0, sizeof s_rbc_mine_f);
        for (int i = 0; i < MAX_PEERS; ++i) { memset(s_peer[i].rbc_f, 0, sizeof s_peer[i].rbc_f); s_peer[i].ahead = 0.0f; s_peer[i].differs = 0; }
        s_rbc_sent = 0;
        for (int s = 0; s < MAX_PLAYERS; ++s)
            for (int i = 0; i < s_delay; i++) s_at[s][i % RING] = GetTickCount();
        say("rollback play, %d players (own buttons %d frames late, window %d frames)", s_slots, RB_LOCAL_DELAY, RB_WINDOW);
    }
    const int resim = psx_modrb_resimulating();
    if (!net_poll()) return;
    if (!resim) {   /* this player's buttons, fixed once sent */
        const uint32_t ahead = s_frame + (uint32_t)RB_LOCAL_DELAY;
        while ((int32_t)(ahead - s_last_sent) > 0) {
            s_last_sent++;
            local_store(s_last_sent, &mine);
            PadMsg m = { s_last_sent, PAD_TAG(s_slot), mine };
            if (!send_msg_all(MSG_PAD, &m, sizeof m)) { close_all(1, "the connection broke"); return; }
        }
        udp_send();
    }
    uint32_t bad = rb_confirm();
    /* too far ahead of what the others confirmed: wait, as lockstep does */
    if (!resim && bad == 0xFFFFFFFFu && s_frame - s_rb_confirmed >= (uint32_t)RB_WINDOW) {
        s_rb_stalls++;
        if (!wait_remote(s_rb_confirmed)) return;
        bad = rb_confirm();
    }
    if (!resim) {
        /* All the PCs see about the same network delay, so the one that is
         * further past its confirmed frames is simply ahead in time: it gives
         * the slowest a little of each frame to catch up (otherwise it would
         * run into the window and stop in jolts). */
        s_rb_ahead_avg = s_rb_ahead_avg * 0.9f + (float)(s_frame - s_rb_confirmed) * 0.1f;
        float peer_ahead = 1e9f;
        for (int i = 0; i < s_npeers; ++i) if (s_peer[i].ahead < peer_ahead) peer_ahead = s_peer[i].ahead;
        if (!s_npeers) peer_ahead = s_rb_ahead_avg;
        const float lead = (s_rb_ahead_avg - peer_ahead) * 0.5f;   /* frames */
        extern void psx_mod_pacer_shift_ms(double ms);
        if (!psx_mod_read_byte(SPLIT_SCREEN_AT) && s_frame > 120u) {
            /* Loading and the menus: catch up at once (a still picture hides
             * it), so a race starts with the PCs together. The sound is made
             * with the pictures: only what is stored of it may be used up, or
             * the music slows down. */
            extern int psx_audio_out_stats(double*, double*, uint64_t*, uint64_t*, double*, int*, int*);
            double fill = 0.0, target = 0.0, corr;
            uint64_t under, over;
            int legacy = 1, rate;
            const int sound = psx_audio_out_stats(&fill, &target, &under, &over, &corr, &legacy, &rate) && !legacy;
            const double spare = sound ? fill - target * 0.6 : 16.0;
            if (lead >= 1.0f && spare > 0.0) {
                const double ms = lead > 2.0f ? 16.0 : (double)lead * 4.0;
                psx_mod_pacer_shift_ms(ms < spare ? ms : spare);
                s_rb_slowed++;
            }
        } else if (lead >= 0.75f && s_frame > 120u) {
            psx_mod_pacer_shift_ms(lead > 4.0f ? 2.0 : (double)lead * 0.5);   /* the frame cadence, half a ms per frame of lead */
            s_rb_slowed++;
        }
    }
    if (!resim && bad != 0xFFFFFFFFu && !s_rb_refused) {
        /* frame `bad` was played with a wrong guess: back to the tick that
         * holds the frames below it, at the end of this boundary */
        /* (a tick without a snapshot: from the newest one before it; the
         * frames in between are replayed with the buttons already confirmed) */
        const uint32_t from = psx_modrb_snapshot_at_or_before(bad);
        if (!from || s_frame - from >= (uint32_t)RING - 4u || !psx_modrb_rewind(from)) {
            PsxModRbStats st;
            psx_modrb_get_stats(&st);
            say("rollback refused: frame %u wrong, now %u, tick %u, snapshots %u (failed %u), loads %u (failed %u), held %d",
                bad, s_frame, psx_modrb_tick(), (unsigned)st.saves, (unsigned)st.save_failures, (unsigned)st.loads,
                (unsigned)st.load_failures, psx_modrb_can_rewind(bad));
            /* not the end: all go on from the host's game, sent again (the
             * frames until it comes are played on, and then replaced) */
            s_rb_refused = 1;
            if (s_role == ROLE_HOST) s_resync_wanted = 2;
            else send_msg_all(MSG_RESYNC, &s_epoch, 4);
        } else {
            s_rb_rollbacks++;
            if (s_frame - from > s_rb_deepest) s_rb_deepest = s_frame - from;
        }
    }
    /* this frame's buttons */
    const uint32_t f = s_frame;
    /* A guess must be one the machine can take back: with no snapshot at or
     * before this frame yet (the first frames of the session), wait for the
     * real buttons as lockstep does. */
    if (!resim && !remote_ready(f) && !psx_modrb_snapshot_at_or_before(f)) {
        if (!wait_remote(f)) return;
    }
    PSXModPad all[MAX_PLAYERS];
    int guessed = 0;
    for (int s = 0; s < MAX_PLAYERS; ++s) {
        if (s >= s_slots) { neutral(&all[s]); continue; }
        if (s == s_slot) { all[s] = s_pad[s][f % RING]; continue; }
        if (slot_ready(s, f)) {
            all[s] = s_pad[s][f % RING];
            if (f >= s_last_frame[s]) { s_last[s] = all[s]; s_last_frame[s] = f; }
        } else {
            all[s] = s_last[s];
            guessed = 1;
        }
        s_used[s][f % RING] = all[s];
    }
    if (guessed && !resim) s_rb_guessed++;
    s_used_tag[f % RING] = f + 1;
    frame_pads(pads, all);

    {   /* test: TSR_ONLINE_TRACE=FIRST,LAST[,words]: a sum of every 256 bytes of
         * the RAM at each frame (or the RAM itself), online_trace_pN.bin */
        static int first = -1, last, whole;
        static FILE* tf;
        static uint32_t row[0x80000];
        if (first < 0) {
            const char* e = getenv("TSR_ONLINE_TRACE");
            first = 0;
            if (e && sscanf(e, "%d,%d,%d", &first, &last, &whole) < 2) last = 0;
        }
        if (last && s_epoch <= 1u && (int)f >= first && (int)f <= last) {
            if (!tf) { char path[64]; snprintf(path, sizeof path, "online_trace_p%d.bin", s_slot + 1); tf = fopen(path, "wb"); }
            for (uint32_t w = 0; w < 0x80000u; ++w) {
                const uint32_t v = psx_mod_read_word(0x80000000u + 4u * w);
                if (whole) row[w] = v;
                else { if (!(w & 63u)) row[w >> 6] = 2166136261u; row[w >> 6] = (row[w >> 6] ^ v) * 16777619u; }
            }
            if (tf) { fwrite(&f, 4, 1, tf); fwrite(row, 4, whole ? 0x80000u : 0x2000u, tf); fflush(tf); }
        }
    }
    if (env_on("TSR_ONLINE_CYC")) {   /* test: the machine's clock at every confirmed frame (the PCs' must be alike) */
        extern uint64_t psx_cycle_count;
        extern uint32_t interrupts_get_cycles_since_vblank(void);
        static uint64_t cyc[64];
        static uint32_t since[64], replays[64], next;
        if (!resim && f < next) next = 0;   /* a new session */
        cyc[f % 64u] = psx_cycle_count; since[f % 64u] = interrupts_get_cycles_since_vblank();
        replays[f % 64u] = resim ? replays[f % 64u] + 1u : 0u;
        for (; !resim && next < s_rb_confirmed && next < f; ++next)
            fprintf(stdout, "CYC %u %u %llu %u %u\n", s_epoch, next, (unsigned long long)cyc[next % 64u], since[next % 64u], replays[next % 64u]);
    }
    /* the checksum of the game before frame f, sent once every frame below f
     * is confirmed (a replay through f computes it again) */
    if (f && f % CHECK_EVERY == 0) {
        if (env_on("TSR_ONLINE_DUMP")) {   /* test: the RAM of each check (a replay writes it again) */
            char path[96];
            snprintf(path, sizeof path, "online_ram_p%d_%u.bin", s_slot + 1, f);
            FILE* df = fopen(path, "wb");
            if (df) {
                for (uint32_t a = 0x80000000u; a < 0x80200000u; a += 4) { uint32_t w = psx_mod_read_word(a); fwrite(&w, 4, 1, df); }
                fclose(df);
            }
        }
        {
            const uint32_t k = (f / CHECK_EVERY) & 1u;
            if (!s_rb_keep[k]) s_rb_keep[k] = (uint32_t*)malloc(RB_KEEP_WORDS * 4u);
            if (s_rb_keep[k]) {
                for (uint32_t w = 0; w < RB_KEEP_WORDS; ++w) s_rb_keep[k][w] = psx_mod_read_word(0x80010000u + w * 4u);
                s_rb_keep_f[k] = f;
            }
        }
        s_rbc_mine[(f / CHECK_EVERY) % 8u] = rb_crc();
        s_rbc_mine_f[(f / CHECK_EVERY) % 8u] = f;
    }
    {
        const uint32_t next = s_rbc_sent + CHECK_EVERY;
        const uint32_t i = (next / CHECK_EVERY) % 8u;
        if (!resim && s_rbc_mine_f[i] == next && s_rb_confirmed >= next) {
            uint32_t body[3] = { next, s_rbc_mine[i], s_epoch };
            send_msg_all(MSG_CHECK, body, sizeof body);
            s_rbc_sent = next;
            for (int k = 0; k < s_npeers; ++k) rb_check_compare(&s_peer[k], next);
        }
    }
    if (!resim && f && f % 600u == 0u) {
        float peer_ahead = 0.0f;
        for (int i = 0; i < s_npeers; ++i) if (s_peer[i].ahead > peer_ahead) peer_ahead = s_peer[i].ahead;
        say("rollback: %u rollbacks so far (deepest %u frames), %u frames guessed, %u waits, %u frames slowed; %.1f frames ahead of the confirmed ones (others up to %.1f)",
            s_rb_rollbacks, s_rb_deepest, s_rb_guessed, s_rb_stalls, s_rb_slowed, s_rb_ahead_avg, peer_ahead);
    }
    s_frame++;
}
#endif

/* TEST (TSR_RB_TEST="N,K"): in the scripted race, every N boundaries rewind K
 * ticks and replay them with the same pads; the game-relevant RAM at every
 * replayed boundary must equal what the live run had there. */
static uint32_t rb_test_crc(void) {
    uint32_t h = 2166136261u;
    for (uint32_t a = 0x80010000u; a < CHECK_END; a += 4) {
        if (check_skips(a)) continue;
        h = (h ^ psx_mod_read_word(a)) * 16777619u;
    }
    return h;
}
/* TSR_RB_TEST_GUESS: as online, the frames about to be taken back are played
 * with other buttons (held as they were before); the first replay, with the
 * right ones, is the measure, a second replay must equal it. */
static int s_rbt_guess, s_rbt_pass;
static unsigned s_rbt_older;   /* rewinds from an older snapshot (none at the tick wanted), as online */
static int rbt_rewind(uint32_t tick) {
    const uint32_t from = psx_modrb_snapshot_at_or_before(tick);
    if (!from) return 0;
    if (from != tick && ++s_rbt_older <= 12u) { fprintf(stdout, "TSR RB TEST: tick %u from the snapshot of %u\n", tick, from); fflush(stdout); }
    return psx_modrb_rewind(from);
}
static int s_rbt_live;   /* this call's frame is a live one (a rewind asked for counts as a replay already) */
static void rb_test(unsigned since_race) {
    extern uint64_t psx_cycle_count;
    static uint64_t clk[64];
    static unsigned clk_bad;
    static int guess = -1;
    if (guess < 0) guess = env_on("TSR_RB_TEST_GUESS");
    static int n = -1, k;
    static uint32_t crc[64], crc_tick[64];
    static unsigned rewinds, compared, mismatched, refused, live_since;
    if (n < 0) {
        const char* e = getenv("TSR_RB_TEST");
        n = 0;
        if (e && e[0]) { n = atoi(e); const char* c = strchr(e, ','); k = c ? atoi(c + 1) : 4; }
    }
    if (!n || (since_race < 700u && !env_on("TSR_RB_TEST_MENU"))) return;
    s_rbt_live = !psx_modrb_resimulating();
    if (!psx_modrb_enabled()) { extern void tsr_native_scene_on_rollback(void); psx_modrb_enable((void (*)(uint32_t))(void*)tsr_native_scene_on_rollback); return; }
    const uint32_t done = psx_modrb_tick();          /* the RAM now: the end of this tick */
    const uint32_t c = rb_test_crc();
    /* the live RAM of the last 16 ticks, to name what a replay changed */
    #define RBT_WORDS ((CHECK_END - 0x80010000u) / 4u)
    static uint32_t* s_ram[16];
    static uint32_t s_ram_tick[16];
    uint32_t* cur = NULL;
    if (!psx_modrb_resimulating() || s_rbt_pass == 1) {
        uint32_t k = done % 16u;
        if (!s_ram[k]) s_ram[k] = (uint32_t*)malloc(RBT_WORDS * 4u);
        if (s_ram[k]) {
            for (uint32_t w = 0; w < RBT_WORDS; ++w) s_ram[k][w] = psx_mod_read_word(0x80010000u + w * 4u);
            s_ram_tick[k] = done;
        }
    } else if (s_ram[done % 16u] && s_ram_tick[done % 16u] == done) {
        cur = s_ram[done % 16u];
    }
    if (psx_modrb_resimulating() && crc_tick[done % 64u] == done && s_rbt_pass != 1) {
        compared++;
        if (clk[done % 64u] != psx_cycle_count && ++clk_bad <= 6u) {
            fprintf(stdout, "TSR RB TEST: CLOCK at tick %u: %lld cycles off\n", done, (long long)(psx_cycle_count - clk[done % 64u]));
            fflush(stdout);
        }
        if (crc[done % 64u] != c) {
            mismatched++;
            if (mismatched <= 8u) {
                fprintf(stdout, "TSR RB TEST: MISMATCH at tick %u (live %08X, replay %08X)\n", done, crc[done % 64u], c);
                if (cur) {
                    unsigned shown = 0;
                    for (uint32_t w = 0; w < RBT_WORDS && shown < 16u; ++w) {
                        const uint32_t a = 0x80010000u + w * 4u, v = psx_mod_read_word(a);
                        if (v != cur[w]) { fprintf(stdout, "  %08X: live %08X replay %08X\n", a, cur[w], v); shown++; }
                    }
                }
                fflush(stdout);
            }
        }
    }
    crc[done % 64u] = c;
    crc_tick[done % 64u] = done;
    clk[done % 64u] = psx_cycle_count;
    if (guess) {
        if (psx_modrb_resimulating()) return;
        s_rbt_guess = 0;
        if (s_rbt_pass == 1) {            /* replayed right: the same again */
            s_rbt_pass = rbt_rewind(done - (uint32_t)k - 1u) ? 2 : 0;
            if (!s_rbt_pass) refused++;
            return;
        }
        s_rbt_pass = 0;
        ++live_since;
        if (live_since >= (unsigned)(n - k)) s_rbt_guess = 1;
        if (live_since >= (unsigned)n && done > (uint32_t)k + 2u) {
            live_since = 0;
            if (rbt_rewind(done - (uint32_t)k)) { rewinds++; s_rbt_pass = 1; } else { refused++; s_rbt_guess = 0; }
        }
    } else if (!psx_modrb_resimulating() && ++live_since >= (unsigned)n && done > (uint32_t)k + 2u) {
        live_since = 0;
        if (psx_modrb_rewind(done - (uint32_t)k)) rewinds++; else refused++;
    }
    if (rewinds && rewinds % 20u == 0u && live_since == 1u) {
        PsxModRbStats st;
        psx_modrb_get_stats(&st);
        fprintf(stdout, "TSR RB TEST: %u rewinds (%u refused), %u boundaries compared, %u mismatched; snapshots %llu avg %.2f ms, loads %llu avg %.2f ms, %llu frames replayed\n",
                rewinds, refused, compared, mismatched, (unsigned long long)st.saves, st.saves ? st.save_ms / (double)st.saves : 0.0,
                (unsigned long long)st.loads, st.loads ? st.load_ms / (double)st.loads : 0.0, (unsigned long long)st.resim_frames);
        fflush(stdout);
    }
}

static int xp_view_kart(void);
static uint32_t s_xp_flips, s_xp_charsel_seen;   /* (defined with the select below) */
static int s_xp_local;   /* (defined with xp_session) */
static int s_xp_fake4;   /* test (TSR_XP_FAKE4): this PC alone plays as a four-player session's player 1 */
#define XP_PADS_ADDR 0x800AA0C4u
/* the start state (or a resync's) is loaded: what belongs to the frames before
 * it goes, as after a rollback */
static void resync_done(void) {
    if (s_resyncing) s_nlines = 0;
    s_resyncing = s_rb_refused = s_resync_wanted = s_state_in = 0;
    s_check_mine_ok = 0;
    s_crc_next = 0;
    for (int i = 0; i < MAX_PEERS; ++i) { s_peer[i].differs = 0; s_peer[i].check_ok = 0; }
}

static void watch_tick(uint16_t buttons);
static void online_pads(PSXModPad pads[2]) {
#if defined(_WIN32)
    {   /* test (TSR_AUTORACE): from the main menu into a two-player race by
         * itself, the same buttons on the same frames every run -- Circle on
         * the main menu (two players), then Cross from each pad in turn
         * through the character and track select; in the race pad 1 holds
         * Cross (accelerate). No save state involved. */
        static int s_auto = -1, s_stage;
        static unsigned s_calls, s_menu_calls, s_race_at;
        if (s_auto < 0) s_auto = env_on("TSR_AUTORACE");
        if (s_auto) {
            s_calls++;
            { extern int g_snap_bench_req; if (s_stage == 3) g_snap_bench_req = 1; }   /* test: PSX_SNAP_BENCH */
            if (s_stage < 3 && s_calls > 900u && env_on("TSR_RB_TEST_MENU")) rb_test(700u);
            if (s_stage == 0) {
                /* up to the main menu: Start, then Triangle, in turn (the
                 * title and the screen after it), none once the menu shows */
                if (main_menu_shown()) s_menu_calls++;
                else {
                    const unsigned ph = s_calls % 120u;
                    s_menu_calls = 0;
                    if (s_calls > 200u && ph < 6u) pads[0].buttons = (uint16_t)~BTN_START;
                    if (s_calls > 200u && ph >= 60u && ph < 66u) pads[0].buttons = (uint16_t)~BTN_TRIANGLE;
                }
                if (s_menu_calls >= 120u) { s_stage = 1; s_menu_calls = 0; }
            } else if (s_stage == 1) {
                pads[0].buttons = (uint16_t)~BTN_CIRCLE;
                if (++s_menu_calls >= 8u) { s_stage = 2; s_menu_calls = 0; }
            } else if (s_stage == 2) {
                const unsigned ph = s_menu_calls++ % 60u;
                if (ph >= 30u && ph < 36u) pads[0].buttons = (uint16_t)~BTN_CROSS;
                if (ph >= 45u && ph < 51u) pads[1].buttons = (uint16_t)~BTN_CROSS;
                if (psx_mod_read_byte(0x800A9D34u)) {   /* EU: the two-player race is on */
                    s_stage = 3; s_race_at = s_calls;
                    {   /* measure 1000 frames, from 1200 frames on (the kart holding Cross by then) */
                        extern void psx_runtime_perf_bench_arm(uint32_t after, uint32_t frames);
                        psx_runtime_perf_bench_arm(1200u, 1000u);
                    }
                    fprintf(stdout, "TSR TEST: race on at pad call %u\n", s_calls);
                    fflush(stdout);
                }
            } else {
                if (s_calls - s_race_at > 500u && !env_on("TSR_XP_DRIVE")) pads[0].buttons = (uint16_t)~BTN_CROSS;
                rb_test(s_calls - s_race_at);
                {   /* test (TSR_DUMPAT="N,file"): the game's memory N calls into the race */
                    const char* e = getenv("TSR_DUMPAT");
                    if (e && e[0] && (s_calls - s_race_at) % (unsigned)atoi(e) == 0u) {
                        const char* fn = strchr(e, ',');
                        char path[300];
                        if (fn) snprintf(path, sizeof path, "%s_%05u.bin", fn + 1, s_calls - s_race_at);
                        FILE* df = fn ? fopen(path, "wb") : NULL;
                        if (df) {
                            for (uint32_t a = 0x80000000u; a < 0x80200000u; a += 4) { uint32_t w = psx_mod_read_word(a); fwrite(&w, 4, 1, df); }
                            fclose(df);
                        }
                    }
                }
            }
        }
    }
    {   /* test (TSR_RB_TEST): a replayed frame gets the buttons the frame it
         * replaces had (the scripted buttons follow a host counter); players
         * 3-4 of a pretend session (TSR_XP_FAKE4) hold Cross */
        static PSXModPad s_rec[64][2];
        static uint32_t s_rec_tick[64];
        if (getenv("TSR_RB_TEST") && psx_modrb_enabled()) {
            const uint32_t t = psx_modrb_tick();
            if (s_rbt_live) { s_rec[t % 64u][0] = pads[0]; s_rec[t % 64u][1] = pads[1]; s_rec_tick[t % 64u] = t + 1u;
                static PSXModPad s_before[2];
                if (s_rbt_guess) { pads[0] = s_before[0]; pads[1] = s_before[1]; }
                else { s_before[0] = pads[0]; s_before[1] = pads[1]; } }
            else if (s_rec_tick[t % 64u] == t + 1u) { pads[0] = s_rec[t % 64u][0]; pads[1] = s_rec[t % 64u][1]; }
        }
        if (s_xp_fake4 || s_xp_local) {
            /* test (TSR_XP_DRIVE): in the race this PC's pad drives kart 3,
             * player 1 holds Cross */
            static int s_drive = -1;
            if (s_drive < 0) s_drive = env_on("TSR_XP_DRIVE");
            static int s_selpad = -1;
            if (s_selpad < 0) s_selpad = env_on("TSR_XP_SELPAD");
            uint16_t p3 = s_xp_fake4 ? 0x4000u : 0u, p4 = p3;
            if (s_drive && xp_view_kart() >= 0) {
                p3 = (uint16_t)~pads[0].buttons;
                pads[0].buttons = (uint16_t)~BTN_CROSS;
            }
            /* test (TSR_XP_SELPAD): on the select this PC's pad steers player
             * 3 while L2 is held, player 4 while R2 is held */
            if (s_selpad && s_xp_flips - s_xp_charsel_seen < 4u) {
                const uint16_t held = (uint16_t)~pads[0].buttons;
                p3 = p4 = 0;
                if (held & 0x0001u) { p3 = (uint16_t)(held & ~0x0001u); pads[0].buttons = 0xFFFFu; }
                else if (held & 0x0002u) { p4 = (uint16_t)(held & ~0x0002u); pads[0].buttons = 0xFFFFu; }
            }
            /* players 3-4's own controllers, set in the launcher */
            {
                PSXModPad x;
                if (psx_mod_read_player_pad(2, &x)) p3 = (uint16_t)~x.buttons;
                if (psx_mod_read_player_pad(3, &x)) p4 = (uint16_t)~x.buttons;
            }
            if (psx_mod_read_half(XP_PADS_ADDR) != p3) psx_mod_write_half(XP_PADS_ADDR, p3);
            if (psx_mod_read_half(XP_PADS_ADDR + 2u) != p4) psx_mod_write_half(XP_PADS_ADDR + 2u, p4);
        }
    }
    {   /* the settings page of this PC: its buttons go no further (tsr_settings.c) */
        extern int tsr_settings_pads(PSXModPad pads[2]);
        extern int tsr_settings_sound(void);
        if (!psx_modrb_resimulating()) (void)tsr_settings_pads(pads);
        if (tsr_settings_sound() && s_state != ST_PLAY) s_menu_move_snd = 1;   /* online the game's sounds are everybody's */
    }
    if (!psx_modrb_resimulating()) watch_tick(pads[0].buttons);
    if (env_on("TSR_TEST_KNOCKOUT") && psx_mod_read_byte(0x800A9D34u) && !psx_mod_read_byte(0x800A97E8u) && !psx_mod_read_byte(0x800A97EAu))
        psx_mod_write_byte(0x800A97E5u, 2u);   /* test: the race that drops the last of every lap */
    take_request();
    if (s_state == ST_PLAY) far_words(1);
    if (s_state != ST_PLAY) ui_pads(pads);   /* the online menu may have the buttons */
    {   /* Host and Join press Circle ("2 PLAYERS") for the two-player select;
         * with no controller on port 2 the game greys that line and stays on
         * the main menu. While the online menu or a session needs it, port 2
         * has a controller (buttons released; from the online menu on: the
         * game takes a frame or more to see it); back on the main menu it goes
         * as it was. */
        extern void sio_set_pad_connected(int slot, int connected);
        static int s_p2_forced;
        const int need = s_in_charsel || s_inject_n > 0 || s_ui == UI_MENU || s_ui == UI_HOSTING || s_ui == UI_JOINING ||
                         (s_state != ST_OFF && s_state != ST_DEAD);
        if (need && !pads[1].connected) {
            pads[1].buttons = 0xFFFFu;
            pads[1].lx = pads[1].ly = pads[1].rx = pads[1].ry = 0x80u;
            pads[1].analog = 0; pads[1].connected = 1;
            s_p2_forced = 1;
        } else if (s_p2_forced && !need && main_menu_shown()) {
            s_p2_forced = 0;
            if (!pads[1].connected) sio_set_pad_connected(1, 0);
        }
    }
    {   /* the lines queued now, for a rollback to this boundary (the snapshot
         * taken after it is the next tick's) */
        const uint32_t t = (psx_modrb_tick() + 1u) % LINES_RING;
        const int n = s_nlines < 2 ? s_nlines : 2;
        s_lines_ring[t].n = n;
        for (int i = 0; i < n; ++i) s_lines_ring[t].l[i] = s_lines[i];
    }
    /* this PC's player: the pad on port 1 */
    PSXModPad mine = pads[0];
    mine.connected = 1;
    if (s_state == ST_PLAY && !psx_modrb_resimulating()) {
        /* the main menu while online: Select leaves the game (the others are
         * told the connection was lost) */
        const uint16_t pressed = (uint16_t)(s_prev_buttons & ~mine.buttons);
        s_prev_buttons = mine.buttons;   /* (the online menu's too: Select not taken twice) */
        s_ui_frame++;
        if ((pressed & BTN_SELECT) && main_menu_shown()) tsr_online_cancel();
    }
    {   /* test (TSR_ONLINE_AUTOPAD, on a PC that joined): its player presses
         * Cross now and then (the character select); players 3-4 hold it and
         * steer left and right by turns */
        static int s_autopad = -1;
        static uint32_t s_n;
        if (s_autopad < 0) s_autopad = env_on("TSR_ONLINE_AUTOPAD");
        if (s_autopad && s_state == ST_PLAY) {
            s_n++;
            if (s_slot >= 2) {
                uint16_t b = BTN_CROSS;
                if ((s_n / 90u + (uint32_t)s_slot) & 1u) b |= s_slot == 2 ? 0x0080u : 0x0020u;   /* left / right */
                mine.buttons = (uint16_t)~b;
            } else if (s_n % 60u < 6u) {
                mine.buttons = (uint16_t)~BTN_CROSS;
            }
        }
    }
    if (s_state == ST_PLAY && !psx_modrb_resimulating()) {
        {   /* test (TSR_ONLINE_BREAK=N): this PC's game goes its own way at frame N (once) */
            static int s_break = -1;
            if (s_break < 0) { const char* v = getenv("TSR_ONLINE_BREAK"); s_break = v ? atoi(v) : 0; }
            if (s_break > 0 && s_frame == (uint32_t)s_break) {
                psx_mod_write_word(0x800AA0C0u + 8u, 0x12345678u);
                say("test: this game made different at frame %u", s_frame);
                s_break = 0;
            }
        }
        {   /* test (TSR_ONLINE_RESYNC=N): the host sends its game again every N frames */
            static int s_every = -1;
            static uint32_t s_n;
            if (s_every < 0) { const char* v = getenv("TSR_ONLINE_RESYNC"); s_every = v ? atoi(v) : 0; }
            if (s_every > 0 && s_role == ROLE_HOST && ++s_n % (uint32_t)s_every == 0u) s_resync_wanted = 2;
        }
        /* The games differ (two checks in a row did not match): all go on
         * from the host's game, sent again -- a moment's pause instead of
         * different games until the end. Each time the next one waits twice
         * as long, should something part them for good. */
        if (s_resync_wanted && s_role == ROLE_HOST && (s_resync_wanted == 2 || GetTickCount() - s_resync_at > s_resync_gap)) {
            s_resync_wanted = 0;
            s_resync_at = GetTickCount();
            if (s_resync_gap < 600000u) s_resync_gap *= 2u;
            s_resyncing = 1;
            psx_modrb_disable();
            say("the games differ: sending the host's game again (frame %u)", s_frame);
            s_state = ST_SAVE;
        } else if (s_state_in && s_role == ROLE_JOIN) {
            s_state_in = 0;
            s_resyncing = 1;
            psx_modrb_disable();
            s_join_loading = 0;
            say("the host sends its game again (frame %u)", s_frame);
            s_state = ST_LOAD;
        }
    }
    switch (s_state) {
    case ST_WAIT:
        try_connect();
        return;
    case ST_PING: {   /* host: how far away are the other players? */
        if (!net_poll()) return;   /* what arrived first (another PC's reason, when it leaves) */
        if (s_pings_sent < PINGS) {
            uint32_t i = (uint32_t)s_pings_sent;
            s_ping_sent[i] = GetTickCount();
            send_msg_all(MSG_PING, &i, 4);
            s_pings_sent++;
            return;
        }
        DWORD rtt_max = 0;
        for (int i = 0; i < s_npeers; ++i) {
            if (s_peer[i].pongs < PINGS) {
                if (GetTickCount() - s_ping_sent[0] > 10000) close_all(1, "a player does not answer");
                return;
            }
            if (s_peer[i].rtt_max > rtt_max) rtt_max = s_peer[i].rtt_max;
        }
        if (!s_delay_fixed) {
            int d = (int)((rtt_max / 2 + FRAME_MS - 1) / FRAME_MS) + 2 + (s_slots > 2 ? 1 : 0);
            s_delay = d < MIN_DELAY ? MIN_DELAY : d > MAX_DELAY ? MAX_DELAY : d;
        }
        s_ping_delay = s_delay;
        uint32_t d = (uint32_t)s_delay;
        send_msg_all(MSG_DELAY, &d, 4);
        say("ping %u ms: buttons %u frames late", (unsigned)rtt_max, d);
        s_state = ST_SAVE;
        return;
    }
    case ST_SAVE:   /* host: the state the game continues from on every PC */
        if (!psx_mod_state_save(STATE_SLOT)) { close_all(1, "could not save the state"); return; }
        s_state = ST_SEND;
        pads[0] = mine; neutral(&pads[1]);   /* this frame belongs to no one */
        return;
    case ST_SEND: {
        if (psx_mod_state_pending()) { neutral(&pads[1]); return; }
        uint8_t* data = NULL;
        size_t size = 0;
        if (!psx_mod_state_read(STATE_SLOT, &data, &size) || !send_msg_all(MSG_STATE, data, (uint32_t)size)) {
            free(data); close_all(1, "could not send the state"); return;
        }
        s_epoch++;   /* the buttons after this state are the new start's */
        s_send_data = data;
        s_send_size = size;
        s_send_start = GetTickCount();
        s_state = ST_DRAIN;
        neutral(&pads[1]);
        return;
    }
    case ST_DRAIN: {   /* host: the game goes on while the network takes the state */
        neutral(&pads[1]);
        /* what comes meanwhile is only kept (the first who has loaded sends
         * its first frames already): read when playing starts */
        for (int i = 0; i < s_npeers; ++i)
            if (!flush(&s_peer[i]) || !pump(&s_peer[i])) { close_all(1, "a player left"); return; }
        if (tx_pending()) {
            if (GetTickCount() - s_send_start > 120000u) close_all(1, "a player does not take the state");
            return;
        }
        /* The host loads the state it sent, as the other PCs do: what a
         * state does not hold (the disc's and the sound chip's progress
         * inside their current work) then restarts the same on every PC. */
        const int loaded = psx_mod_state_load(s_send_data, s_send_size);
        const unsigned size = (unsigned)s_send_size;
        free(s_send_data); s_send_data = NULL;
        if (!loaded) { close_all(1, "could not reload the state"); return; }
        say("state sent (%u bytes in %u ms)", size, (unsigned)(GetTickCount() - s_send_start));
        s_state = ST_RELOAD;
        return;
    }
    case ST_RELOAD:   /* host: its own load of the state sent */
        if (psx_mod_state_pending()) return;
        if (!psx_mod_state_ok()) { close_all(1, "could not reload the state"); return; }
        say("state reloaded, playing (buttons %d frames late)", s_delay);
        resync_done();
        s_state = ST_PLAY;
        s_frame = 0;
        break;   /* the first frame after the load: lockstep frame 0, as on the other PCs */
    case ST_LOAD: {   /* join: wait for the host's start and state, load it */
        if (s_join_loading) {
            if (psx_mod_state_pending()) return;
            /* A load can be refused (this PC's game still starting): the games
             * would play on from different states. Again until it is taken. */
            if (!psx_mod_state_ok()) {
                const uint32_t now = GetTickCount();
                if (now - s_join_since > 10000u || !s_join_data) { join_data_free(); close_all(1, "could not load the state"); return; }
                if (now - s_join_try < 100u) return;
                s_join_try = now;
                s_join_tries++;
                (void)psx_mod_state_load(s_join_data, s_join_size);
                return;
            }
            if (s_join_tries) say("the state was taken at try %d", s_join_tries + 1);
            join_data_free();
            s_join_loading = 0;
            s_state = ST_PLAY;
            s_frame = 0;
            say("state loaded, playing (buttons %d frames late)", s_delay);
            resync_done();
            break;   /* the first frame after the load: lockstep frame 0 */
        }
        if (!net_poll()) return;   /* hello, settings, the start, pings, the delay */
        Peer* h = &s_peer[0];
        uint32_t type, len;
        uint8_t* body;
        if (!message(h, &type, &body, &len) || type != MSG_STATE) return;
        {   /* the state brings the host's button pictures: this PC's own are
             * known first (tsr_buttons.c), at the game's start a moment later */
            extern int tsr_buttons_known(void);
            static uint32_t since;
            if (!tsr_buttons_known()) {
                if (!since) since = GetTickCount() | 1u;
                if (GetTickCount() - since < 8000u) return;
            }
            since = 0;
        }
        if (!psx_mod_state_load(body, len)) { close_all(1, "could not load the state"); return; }
        join_data_free();
        s_join_data = malloc(len);
        if (s_join_data) { memcpy(s_join_data, body, len); s_join_size = len; }
        s_join_since = s_join_try = GetTickCount();
        s_join_tries = 0;
        s_join_loading = 1;
        s_epoch++;
        message_done(h, len);
        return;
    }
    case ST_PLAY:
        break;
    default:
        return;
    }

    /* lockstep: send this player's buttons for frame + delay, play frame
     * with every player's buttons of frame (neutral before the delay) */
    if (s_frame == 0 && !(s_rb && psx_modrb_enabled())) {
        if (s_rb) {
            const int want = s_ping_delay - 2;
            s_rb_local = want < 1 ? 1 : want > 4 ? 4 : want;
            s_delay = s_rb_local;
        }
        memset(s_have, 0, sizeof s_have);
        memset(s_newest, 0, sizeof s_newest);
        for (int s = 0; s < MAX_PLAYERS; ++s)
            for (int i = 0; i < s_delay; i++) {   /* the first frames: nobody presses */
                neutral(&s_pad[s][i % RING]);
                s_have[s][i % RING] = (uint32_t)i + 1;
                s_at[s][i % RING] = 0;
                s_newest[s] = (uint32_t)s_delay;
            }
        s_last_sent = (uint32_t)s_delay - 1u;
        s_send_delay = s_delay;
        s_delay_drop_at = GetTickCount() + 3000;
    }
    if (s_rb) { rb_step(pads, mine); return; }
    /* this player's buttons for the frames up to frame + delay not sent yet
     * (the delay grew: the frames in between get the same buttons; it
     * shrank: nothing new until frame + delay passes what was sent). Each
     * frame's buttons are fixed once sent, so every PC plays the same. */
    {
        const double t = now_ms();
        if (s_prev_exit > 0.0 && s_frame > 1) {
            const double w = t - s_prev_exit;
            s_work_sum += w; s_work_n++;
            if (w > s_work_max) s_work_max = w;
            if (w > 18.0) s_work_over18++;
            if (w > 21.0) s_work_over21++;
        }
    }
    /* every frame, not only when waiting: with the buttons on time over UDP
     * the checks and a player leaving (TCP) would be seen late or never */
    if (!net_poll()) return;
    adapt_delay();
    const uint32_t ahead = s_frame + (uint32_t)s_send_delay;
    while ((int32_t)(ahead - s_last_sent) > 0) {
        s_last_sent++;
        local_store(s_last_sent, &mine);
        PadMsg m = { s_last_sent, PAD_TAG(s_slot), mine };
        if (!send_msg_all(MSG_PAD, &m, sizeof m)) { close_all(1, "the connection broke"); return; }
    }
    udp_send();
    const DWORD wait_start = GetTickCount();
    if (!wait_remote(s_frame)) return;
    {
        const uint32_t w = GetTickCount() - wait_start;
        if (w >= 2) {
            /* waited: another PC's packets were lost or late -- ask (in ours)
             * for a frame further ahead for a while */
            if (s_loss_bonus < 4) s_loss_bonus++;
            s_loss_bonus_drop_at = GetTickCount() + 5000;
            s_stat_waits++;
            s_stat_wait_ms += w;
            if (w > s_stat_wait_max) s_stat_wait_max = w;
        }
        stats_tick();
        s_prev_exit = now_ms();
    }
    {
        PSXModPad all[MAX_PLAYERS];
        for (int s = 0; s < MAX_PLAYERS; ++s) {
            if (s < s_slots) all[s] = s_pad[s][s_frame % RING];
            else neutral(&all[s]);
        }
        frame_pads(pads, all);
    }

    if ((s_frame < 100u || s_frame % CHECK_EVERY == 0) && env_on("TSR_ONLINE_DUMP")) {   /* test: the RAM of the first frames and of each check, to compare */
        char path[96];
        snprintf(path, sizeof path, "online_ram_p%d_e%u_%u.bin", s_slot + 1, (unsigned)s_epoch, s_frame);
        FILE* f = fopen(path, "wb");
        if (f) {
            for (uint32_t a = 0x80000000u; a < 0x80200000u; a += 4) {
                uint32_t w = psx_mod_read_word(a);
                fwrite(&w, 4, 1, f);
            }
            fclose(f);
        }
    }
    if (s_frame && s_frame % CHECK_EVERY == 0) {   /* a check starts */
        s_crc = 0xFFFFFFFFu;
        s_crc_next = 0x80010000u;   /* above the BIOS kernel */
        s_crc_frame = s_frame;
    }
    if (s_crc_next) {
        ram_checksum_part();
        if (!s_crc_next) {   /* the last part: compare */
            s_check_frame = s_crc_frame;
            s_check_mine = ~s_crc;
            s_check_mine_ok = 1;
            uint32_t body[3] = { s_crc_frame, s_check_mine, s_epoch };
            send_msg_all(MSG_CHECK, body, sizeof body);
            for (int k = 0; k < s_npeers; ++k) check_compare(&s_peer[k]);
            if ((s_crc_frame / CHECK_EVERY) % 10 == 0) say("frame %u in step", s_crc_frame);
        }
    }
    s_frame++;
#else
    (void)pads;
#endif
}

/* ---- the room search (the join window's thread) -------------------------- */

#if defined(_WIN32)
static SOCKET s_search = INVALID_SOCKET;
static struct { TsrOnlineRoom room; DWORD seen; } s_rooms[16];
static int s_room_count;
static uint32_t s_search_game;
#endif

int tsr_online_search_start(void) {
#if defined(_WIN32)
    if (s_search != INVALID_SOCKET) return 1;
    if (!net_ready()) return 0;
    s_search = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_search == INVALID_SOCKET) return 0;
    BOOL on = TRUE;
    setsockopt(s_search, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof on);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(TSR_ONLINE_PORT + 1);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_search, (struct sockaddr*)&a, sizeof a) != 0) { close_sock(&s_search); return 0; }
    u_long nb = 1;
    ioctlsocket(s_search, FIONBIO, &nb);
    s_room_count = 0;
    s_search_game = game_code_hash();
    return 1;
#else
    return 0;
#endif
}

int tsr_online_search_poll(TsrOnlineRoom* rooms, int max) {
#if defined(_WIN32)
    if (s_search == INVALID_SOCKET) return 0;
    for (;;) {
        Beacon b;
        struct sockaddr_in from;
        int fl = sizeof from;
        int n = recvfrom(s_search, (char*)&b, sizeof b, 0, (struct sockaddr*)&from, &fl);
        if (n == SOCKET_ERROR) break;
        if (n != (int)sizeof b || b.magic != BEACON_MAGIC || b.version != VERSION || b.game != s_search_game) continue;
        char addr[64];
        inet_ntop(AF_INET, &from.sin_addr, addr, sizeof addr);
        b.name[sizeof b.name - 1] = 0;
        /* one room per host: the same beacon reaches this PC on several networks */
        int i;
        for (i = 0; i < s_room_count; i++)
            if (!strcmp(s_rooms[i].room.name, b.name) && s_rooms[i].room.port == (int)b.port) break;
        if (i == s_room_count) {
            if (s_room_count == 16) continue;
            s_room_count++;
            snprintf(s_rooms[i].room.addr, sizeof s_rooms[i].room.addr, "%s", addr);
        }
        s_rooms[i].room.port = (int)b.port;
        snprintf(s_rooms[i].room.name, sizeof s_rooms[i].room.name, "%s", b.name);
        s_rooms[i].seen = GetTickCount();
    }
    /* a host announces itself every second: gone after a few silent ones */
    for (int i = 0; i < s_room_count;)
        if (GetTickCount() - s_rooms[i].seen > 3500) s_rooms[i] = s_rooms[--s_room_count];
        else i++;
    int n = 0;
    for (int i = 0; i < s_room_count && n < max; i++) rooms[n++] = s_rooms[i].room;
    return n;
#else
    (void)rooms; (void)max;
    return 0;
#endif
}

void tsr_online_search_stop(void) {
#if defined(_WIN32)
    close_sock(&s_search);
    s_room_count = 0;
#endif
}

/* ---- this PC's player's view ---------------------------------------------
 * The game draws both players' views of the split screen, each into its own
 * half of the screen (its drawing area: rows 0-127 the host's player, rows
 * 128-255 the other); this PC shows only its own player's. Nothing of the
 * game changes: the other view is computed as usual and only not drawn, so
 * both PCs keep running the same game. */
#define SPLIT_SCREEN  0x800A9D34u   /* byte, nonzero in two-player races */

static int xp_view_kart(void);
static int s_xp_drawing;
int tsr_online_local_view(void) {
    if (xp_view_kart() >= 0) return 1;   /* players 3-4: drawn as the bottom half (below) */
    return s_view >= 0 && psx_mod_read_byte(SPLIT_SCREEN) ? s_view : -1;
}

/* The two views' rectangles: pointers to x0, y0, x1, y1, centre x, centre y
 * (halfwords); 0-127 and 128-255 in PAL, 0-119 and 120-239 in NTSC. */

/* This PC's view's rows (top, bottom), centre row and the screen's last row; -1 when
 * not online in a split-screen race. */
int tsr_online_view_band(int *top, int *bottom, int *screen_bottom, int *cy) {
    const int view = tsr_online_local_view();
    if (view < 0) return -1;
    const uint32_t mine = psx_mod_read_word(VIEW_TABLE + 4u * (uint32_t)view);
    const uint32_t other = psx_mod_read_word(VIEW_TABLE + 4u * (uint32_t)(view ^ 1));
    if ((mine >> 24) != 0x80u || (other >> 24) != 0x80u) return -1;
    *top = (int16_t)psx_mod_read_half(mine + 2u);
    *bottom = (int16_t)psx_mod_read_half(mine + 6u);
    const int o_bottom = (int16_t)psx_mod_read_half(other + 6u);
    *screen_bottom = *bottom > o_bottom ? *bottom : o_bottom;
    *cy = (int16_t)psx_mod_read_half(mine + 10u);
    return view;
}

/* The list starting now only sets the environment (the flip's PutDrawEnv:
 * drawing area, offset and the black fill that clears the frame before the
 * game draws it)? Players 3-4 keep it: without the clear, where no scenery is
 * drawn (windows, past the walls) the old frames stayed on the screen. */
static int xp_env_only_list(void) {
    uint32_t a = psx_mod_linked_list_address();
    for (int p = 0; p < 4; ++p) {
        const uint32_t tag = psx_mod_read_word(a);
        const uint32_t n = tag >> 24;
        for (uint32_t i = 1; i <= n; ++i) {
            const uint32_t op = psx_mod_read_word(a + 4u * i) >> 24;
            if (op >= 0x20u) { if (op <= 0x7Fu || op < 0xE1u || op > 0xE6u) return 0; }
            else if (op != 0x02u && op != 0x00u && op != 0x01u) return 0;
        }
        if ((tag & 0x00FFFFFFu) == 0x00FFFFFFu) return 1;   /* the list's end */
        a = 0x80000000u | (tag & 0x001FFFFFu);
    }
    return 0;
}

void tsr_online_list_hook(void) {
    if (env_on("TSR_MUTEALL")) psx_mod_set_list_mute(1);   /* test: the game's drawing skipped */
    { extern int psx_modrb_resimulating(void); if (psx_modrb_resimulating()) psx_mod_set_list_mute(1); }   /* replayed frames are not drawn */
    int view = tsr_online_local_view();
    if (xp_view_kart() >= 0 && !s_xp_drawing && !xp_env_only_list()) {   /* players 3-4: only the view drawn for them */
        psx_mod_set_list_mute(1);
        return;
    }
    if (view < 0) {
        psx_mod_set_hidden_area(-1, -1);
        psx_mod_set_area_remap(-1, -1, -1, -1, 0);
        psx_mod_set_hidden_tile(0, 0, 0, 0);
        return;
    }
    const uint32_t mine = psx_mod_read_word(VIEW_TABLE + 4u * (uint32_t)view);
    const uint32_t other = psx_mod_read_word(VIEW_TABLE + 4u * (uint32_t)(view ^ 1));
    if ((mine >> 24) != 0x80u || (other >> 24) != 0x80u) return;
    const int top = (int16_t)psx_mod_read_half(mine + 2u), bottom = (int16_t)psx_mod_read_half(mine + 6u);
    const int cy = (int16_t)psx_mod_read_half(mine + 10u);
    const int o_top = (int16_t)psx_mod_read_half(other + 2u), o_bottom = (int16_t)psx_mod_read_half(other + 6u);
    const int screen_bottom = bottom > o_bottom ? bottom : o_bottom;
    const int boundary = view == 0 ? o_top : top;   /* the bottom view's first row */
    /* the split screen's divider: no split shown */
    psx_mod_set_hidden_tile(0, boundary - 2, 512, 4);
    /* the other view is not drawn; this one fills the screen, its centre
     * moved to the screen's */
    psx_mod_set_hidden_area(o_top, o_bottom);
    psx_mod_set_area_remap(top, bottom, 0, screen_bottom, (screen_bottom + 1) / 2 - cy);
}

/* The Etch A Sketch (the track's map with the karts drawn on it): one per
 * player of a two-player race, drawn by 0x800525B8(kart) from the HUD
 * (0x8003B8B4, every player in turn, then 0x80034E04) in the whole screen's
 * environment, so the other view's hidden area does not take it out: online
 * each PC showed both. The routine also draws random numbers, so it runs on
 * every PC; here the packets it added for the other player (the frame's
 * packet buffer, from the primitive cursor; not read back by the game, not in
 * the online checksum) are emptied: each tag keeps its link, length 0. The
 * second player's own, drawn where it was on its half of the split screen
 * (sliding in from the right edge, over the bar), is moved to where the
 * first player's is: x 128 - a for the first, a + 383 for the second, a =
 * (50 - kart+806) * 256 / 50; y from 0x800A958E (halfword per player). */
#define SKETCH_FN      0x800525B8u
#define SKETCH_NEXT_FN 0x80034E04u
#define SKETCH_PRIM    0x800A9F4Cu
static int s_sketch_kart = -1;
static uint32_t s_sketch_start, s_sketch_kart_addr;

/* moves every vertex of the GPU commands in one packet by (dx, dy) */
static void sketch_move_packet(uint32_t p, uint32_t words, int dx, int dy) {
    uint32_t i = 0;
    #define SK_MOVE(k) do { if ((k) < words) { const uint32_t a = p + 4u * (k); const uint32_t w = psx_mod_read_word(a);         const int x = (int16_t)(w & 0xFFFFu) + dx, y = (int16_t)(w >> 16) + dy;         psx_mod_write_word(a, ((uint32_t)(uint16_t)y << 16) | (uint16_t)x); } } while (0)
    while (i < words) {
        const uint32_t op = psx_mod_read_word(p + 4u * i) >> 24;
        if (op >= 0x20u && op < 0x40u) {          /* polygon */
            const int gour = (op & 0x10u) != 0, quad = (op & 0x08u) != 0, tex = (op & 0x04u) != 0;
            const uint32_t n = quad ? 4u : 3u, per = 1u + (tex ? 1u : 0u) + (gour ? 1u : 0u);
            uint32_t k = i + 1u;
            for (uint32_t v = 0; v < n; ++v) {
                if (gour && v) k++;                   /* the vertex's colour */
                SK_MOVE(k);
                k += 1u + (tex ? 1u : 0u);
            }
            (void)per;
            i = k;
        } else if (op >= 0x40u && op < 0x60u) {   /* line */
            const int gour = (op & 0x10u) != 0, poly = (op & 0x08u) != 0;
            uint32_t k = i + 1u;
            for (uint32_t v = 0; k < words; ++v) {
                if (gour && v) {
                    if (poly && (psx_mod_read_word(p + 4u * k) & 0xF000F000u) == 0x50005000u) break;
                    k++;
                }
                if (poly && (psx_mod_read_word(p + 4u * k) & 0xF000F000u) == 0x50005000u) break;
                SK_MOVE(k);
                k++;
                if (!poly && v == 1u) break;
            }
            i = k + (poly ? 1u : 0u);
        } else if (op >= 0x60u && op < 0x80u) {   /* rectangle */
            SK_MOVE(i + 1u);
            i += 2u + ((op & 0x04u) ? 1u : 0u) + ((op & 0x18u) == 0u ? 1u : 0u);
        } else {
            i++;                                   /* environment: no vertex */
        }
    }
    #undef SK_MOVE
}
/* Every vertex of one packet: box (x0 y0 x1 y1) gathered when pct < 0,
 * else scaled by pct % about (cx, cy) (filled rectangles' sizes too). */
static void sketch_scale_packet(uint32_t p, uint32_t words, int cx, int cy, int pct, int* box) {
    uint32_t i = 0;
    #define SK_XF(k) do { if ((k) < words) { const uint32_t a = p + 4u * (k); const uint32_t w = psx_mod_read_word(a); \
        const int x = (int16_t)(w & 0xFFFFu), y = (int16_t)(w >> 16); \
        if (pct < 0) { if (x < box[0]) box[0] = x; if (y < box[1]) box[1] = y; if (x > box[2]) box[2] = x; if (y > box[3]) box[3] = y; } \
        else { const int nx = cx + (x - cx) * pct / 100, ny = cy + (y - cy) * pct / 100; \
               psx_mod_write_word(a, ((uint32_t)(uint16_t)ny << 16) | (uint16_t)nx); } } } while (0)
    while (i < words) {
        const uint32_t op = psx_mod_read_word(p + 4u * i) >> 24;
        if (op >= 0x20u && op < 0x40u) {
            const int gour = (op & 0x10u) != 0, quad = (op & 0x08u) != 0, tex = (op & 0x04u) != 0;
            const uint32_t n = quad ? 4u : 3u;
            uint32_t k = i + 1u;
            for (uint32_t v = 0; v < n; ++v) {
                if (gour && v) k++;
                SK_XF(k);
                k += 1u + (tex ? 1u : 0u);
            }
            i = k;
        } else if (op >= 0x40u && op < 0x60u) {
            const int gour = (op & 0x10u) != 0, poly = (op & 0x08u) != 0;
            uint32_t k = i + 1u;
            for (uint32_t v = 0; k < words; ++v) {
                if (gour && v) {
                    if (poly && (psx_mod_read_word(p + 4u * k) & 0xF000F000u) == 0x50005000u) break;
                    k++;
                }
                if (poly && (psx_mod_read_word(p + 4u * k) & 0xF000F000u) == 0x50005000u) break;
                SK_XF(k);
                k++;
                if (!poly && v == 1u) break;
            }
            i = k + (poly ? 1u : 0u);
        } else if (op >= 0x60u && op < 0x80u) {
            SK_XF(i + 1u);
            const int var = (op & 0x18u) == 0u, tex = (op & 0x04u) != 0;
            if (var && !tex && pct >= 0 && i + 2u < words) {   /* a filled rectangle's size */
                const uint32_t a = p + 4u * (i + 2u), wh = psx_mod_read_word(a);
                const uint32_t w = (wh & 0xFFFFu) * (uint32_t)pct / 100u, h = (wh >> 16) * (uint32_t)pct / 100u;
                psx_mod_write_word(a, (h << 16) | w);
            }
            i += 2u + (tex ? 1u : 0u) + (var ? 1u : 0u);
        } else {
            i++;
        }
    }
    #undef SK_XF
}
/* the launcher's size for the wrong-way sign (%), read once a frame */
static int sketch_pct(void) {
    static uint32_t s_at = 0xFFFFFFFFu;
    static int s_pct = 100;
    if (s_at != s_xp_flips) {
        char v[16];
        s_pct = psx_mod_option_value("toystoryracer.widescreen", "widescreen", "sketch_size", v, sizeof v) ? atoi(v) : 100;
        if (s_pct < 25 || s_pct > 100) s_pct = 100;
        s_at = s_xp_flips;
    }
    return s_pct;
}
/* A textured rectangle (the sign's frame: a 112x52 sprite) cannot change
 * size: each becomes a packet of no-ops linked to a POLY_FT4 of the same
 * picture, written after the frame's packets (its texture page from the
 * DR_TPAGE drawn before it: the next one in the buffer, AddPrim puts packets
 * in front). */
static void sketch_sprites_to_quads(uint32_t start) {
    const uint32_t end = psx_mod_read_word(SKETCH_PRIM), limit = psx_mod_read_word(0x800A9DF8u);
    uint32_t cur = end;
    for (uint32_t p = start; p < end;) {
        const uint32_t tag = psx_mod_read_word(p), len = tag >> 24;
        const uint32_t op = len ? psx_mod_read_word(p + 4u) >> 24 : 0u;
        if (len >= 3u && op >= 0x64u && op < 0x80u && (op & 0x04u) && (op & 0x18u) != 0x08u) {
            int w = 8, h = 8;
            if ((op & 0x18u) == 0u) {
                if (len < 4u) { p += 4u + 4u * len; continue; }
                const uint32_t wh = psx_mod_read_word(p + 16u);
                w = (int)(wh & 0x3FFu); h = (int)((wh >> 16) & 0x1FFu);
            } else if ((op & 0x18u) == 0x18u) w = h = 16;
            uint32_t page = 0xFFFFFFFFu;   /* the next DR_TPAGE */
            for (uint32_t q = p + 4u + 4u * len; q < end && page == 0xFFFFFFFFu;) {
                const uint32_t t = psx_mod_read_word(q), l = t >> 24;
                for (uint32_t k = 0; k < l; ++k) {
                    const uint32_t wv = psx_mod_read_word(q + 4u + 4u * k);
                    if ((wv >> 24) == 0xE1u) { page = wv & 0x1FFu; break; }
                }
                q += 4u + 4u * l;
            }
            if (page == 0xFFFFFFFFu || w <= 0 || h <= 0 || cur + 40u > limit) { p += 4u + 4u * len; continue; }
            const uint32_t c = psx_mod_read_word(p + 4u), xy = psx_mod_read_word(p + 8u), cuv = psx_mod_read_word(p + 12u);
            const int x = (int16_t)(xy & 0xFFFFu), y = (int16_t)(xy >> 16);
            const uint32_t u = cuv & 0xFFu, v = (cuv >> 8) & 0xFFu, clut = cuv >> 16;
            uint32_t u1 = u + (uint32_t)w, v1 = v + (uint32_t)h;
            if (u1 > 0xFFu) u1 = 0xFFu;
            if (v1 > 0xFFu) v1 = 0xFFu;
            #define SK_XY(X, Y) (((uint32_t)(uint16_t)(Y) << 16) | (uint16_t)(X))
            psx_mod_write_word(cur, (9u << 24) | (tag & 0x00FFFFFFu));
            psx_mod_write_word(cur + 4u, ((0x2Cu | (op & 0x03u)) << 24) | (c & 0x00FFFFFFu));
            psx_mod_write_word(cur + 8u, SK_XY(x, y));
            psx_mod_write_word(cur + 12u, (clut << 16) | (v << 8) | u);
            psx_mod_write_word(cur + 16u, SK_XY(x + w, y));
            psx_mod_write_word(cur + 20u, (page << 16) | (v << 8) | u1);
            psx_mod_write_word(cur + 24u, SK_XY(x, y + h));
            psx_mod_write_word(cur + 28u, (v1 << 8) | u);
            psx_mod_write_word(cur + 32u, SK_XY(x + w, y + h));
            psx_mod_write_word(cur + 36u, (v1 << 8) | u1);
            #undef SK_XY
            /* the sprite's words become GPU no-ops (its length kept: the
             * packets are walked by it), its link on to the quad */
            for (uint32_t k = 1; k <= len; ++k) psx_mod_write_word(p + 4u * k, 0);
            psx_mod_write_word(p, (len << 24) | (cur & 0x00FFFFFFu));
            cur += 40u;
        }
        p += 4u + 4u * len;
    }
    if (cur != end) psx_mod_write_word(SKETCH_PRIM, cur);
}
static void sketch_resize(uint32_t start) {
    const int pct = sketch_pct();
    if (pct >= 100) return;
    {
        const uint32_t e = psx_mod_read_word(SKETCH_PRIM);
        if (e <= start || e - start > 0x4000u) return;
    }
    sketch_sprites_to_quads(start);
    const uint32_t end = psx_mod_read_word(SKETCH_PRIM);
    if (end <= start || end - start > 0x4000u) return;
    int box[4] = { 32767, 32767, -32768, -32768 };
    for (uint32_t p = start; p < end;) {
        const uint32_t tag = psx_mod_read_word(p);
        sketch_scale_packet(p + 4u, tag >> 24, 0, 0, -1, box);
        p += 4u + 4u * (tag >> 24);
    }
    if (box[2] < box[0]) return;
    const int cx = (box[0] + box[2]) / 2, cy = (box[1] + box[3]) / 2;
    for (uint32_t p = start; p < end;) {
        const uint32_t tag = psx_mod_read_word(p);
        sketch_scale_packet(p + 4u, tag >> 24, cx, cy, pct, NULL);
        p += 4u + 4u * (tag >> 24);
    }
}
static int s_quad_hud;   /* the local quarters' HUD being drawn (below) */
static int s_sketch_extra = -1;
static int8_t s_sign[2];          /* players 3-4's wrong-way signs (kart+806, +686: below) */
static uint16_t s_sign_dir[2];
static int s_sign_ok[2];
static int xp_half_h(void);   /* players 3-4's sketch being drawn (as player 2's): its quarter */
static int s_quad;       /* this frame's views are quarters (below) */
static int xp_reveal(void);
static void sketch_flush(void) {
    const int kart = s_sketch_kart;
    s_sketch_kart = -1;
    if (kart < 0) return;
    sketch_resize(s_sketch_start);   /* its size first, about its own centre */
    if (s_quad_hud) {
        /* local quarters: each player's slides in at its quarter's outer
         * edge (the 4:3 frame's edge, where the two-player layout has it, is
         * the middle of a wide quarter: in front of the kart); player 2's
         * moves from its half's row to the top one (its quarter, top right) */
        const uint32_t end = psx_mod_read_word(SKETCH_PRIM);
        if (kart > 1 || end <= s_sketch_start || end - s_sketch_start > 0x4000u) return;
        const int m = xp_reveal();
        int dx = kart == 0 ? -m : m;
        int dy = kart == 0 ? 0 : (int16_t)psx_mod_read_half(0x800A958Eu) - (int16_t)psx_mod_read_half(0x800A9592u);
        if (s_sketch_extra >= 0) {
            /* players 3-4's, drawn as player 2's (x a + 383, player 2's row):
             * at their quarter's outer edge, in the bottom row */
            const int q = s_sketch_extra;
            const int a = (50 - (int)(int8_t)psx_mod_read_byte(s_sketch_kart_addr + 806u)) * 256 / 50;
            dx = (q & 1) ? m : (128 - a - m) - (a + 383);
            dy += (q >> 1) ? xp_half_h() : 0;
        }
        for (uint32_t p = s_sketch_start; p < end;) {
            const uint32_t tag = psx_mod_read_word(p);
            sketch_move_packet(p + 4u, tag >> 24, dx, dy);
            p += 4u + 4u * (tag >> 24);
        }
        return;
    }
    if (s_quad) {   /* the game's own frame under the quarters: drawn again by the quarters' HUD */
        const uint32_t end = psx_mod_read_word(SKETCH_PRIM);
        if (end <= s_sketch_start || end - s_sketch_start > 0x4000u) return;
        for (uint32_t p = s_sketch_start; p < end;) {
            const uint32_t tag = psx_mod_read_word(p);
            psx_mod_write_word(p, tag & 0x00FFFFFFu);
            p += 4u + 4u * (tag >> 24);
        }
        return;
    }
    const int view = tsr_online_local_view();
    if (view < 0 || xp_view_kart() >= 0 || (kart == view && kart != 1)) return;
    const uint32_t end = psx_mod_read_word(SKETCH_PRIM);
    if (end <= s_sketch_start || end - s_sketch_start > 0x4000u) return;
    int dx = 0, dy = 0;
    if (kart == view) {   /* the second player's own: where the first's is */
        const int a = (50 - (int)(int8_t)psx_mod_read_byte(s_sketch_kart_addr + 806u)) * 256 / 50;
        dx = (128 - a) - (a + 383);
        dy = (int16_t)psx_mod_read_half(0x800A958Eu) - (int16_t)psx_mod_read_half(0x800A9592u);
    }
    for (uint32_t p = s_sketch_start; p < end;) {
        const uint32_t tag = psx_mod_read_word(p);
        if (kart != view) psx_mod_write_word(p, tag & 0x00FFFFFFu);
        else sketch_move_packet(p + 4u, tag >> 24, dx, dy);
        p += 4u + 4u * (tag >> 24);
    }
}
static void sketch_hook(struct CPUState* cpu, uint32_t address) {
    sketch_flush();
    if (address != SKETCH_FN || (tsr_online_local_view() < 0 && !s_quad_hud && !s_quad && sketch_pct() >= 100)) return;
    const uint32_t kart = cpu->gpr[4];
    if (kart < 0x800C1478u || (kart - 0x800C1478u) % 812u) return;   /* the karts */
    s_sketch_kart = (int)(int8_t)psx_mod_read_byte(kart + 0x90u);
    s_sketch_kart_addr = kart;
    s_sketch_start = psx_mod_read_word(SKETCH_PRIM);
}

static uint32_t xp_guest_call(struct CPUState* cpu, uint32_t fn, uint32_t ra,
                              uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);
#define XP_ONCE_FN    0x80063D10u

static void online_text_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (s_menu_move_snd) {   /* the select's move sound (25, volume 64), as the game's menus */
        s_menu_move_snd = 0;
        uint32_t keep[32]; memcpy(keep, cpu->gpr, sizeof keep);
        const uint32_t pc = cpu->pc;
        (void)xp_guest_call(cpu, XP_ONCE_FN, cpu->gpr[31], 25u, 5120u, 64u, 64u);
        memcpy(cpu->gpr, keep, sizeof keep); cpu->pc = pc;
    }
    if (online_text_entry(cpu)) psx_mod_finish_function();
}

/* ---- players 3 and 4 --------------------------------------------------------
 *
 * A two-player race has four karts: 0 and 1 driven by the players, 2 and 3 by
 * the game. The race loop (0x80073484) gives every kart its buttons and
 * applies them (0x800673E4): a kart with byte +0x317 bit 0 set gets them from
 * the game's driver 0x800861CC(kart), the others from pad table 0x800A9D80
 * (two entries). Players 3 and 4 drive karts 2 and 3 by answering for that
 * driver: the hook returns their buttons instead of the game's choice.
 */
#define XP_KARTS        0x800C1478u
#define XP_KART_STRIDE  812u
#define XP_KART_COUNT   0x800A9E90u
#define XP_AI_FN        0x800861CCu
static int s_xp_players = -1;      /* extra players (0..2); -1 = read TSR_EXTRA_PLAYERS */
static uint32_t s_xp_frames;

/* The game's button word for extra player i this frame (game bits are the
 * pad's, set when pressed). Test: hold Cross, steer left/right by turns. */
static int s_xp_online;            /* an online session has players 3-4: theirs from the network */
static uint16_t xp_buttons(int i) {
    if (s_xp_online) return psx_mod_read_half(0x800AA0C4u + 2u * (uint32_t)i);   /* this frame's (frame_pads) */
    uint16_t b = 0x4000u;   /* test: Cross (accelerate), steer left/right by turns */
    if ((s_xp_frames / 90u + (uint32_t)i) & 1u) b |= i ? 0x0020u : 0x0080u;   /* right / left */
    return b;
}

static int s_xp_view = -2;            /* kart this PC shows (2, 3), -1 none; -2 = read TSR_XP_VIEW */

/* An online session starts (slots players, this PC is player slot + 1) or
 * ends (0): players 3-4 are the session's, else the test settings. */
static int s_xp_local;   /* players 3-4 on this PC (the main menu's count), no session */
static void xp_session(int slots, int slot) {
    if (!psx_modrb_resimulating()) say("players 3-4: session %d (slot %d)", slots, slot);
    s_xp_local = 0;
    if (slots > 2) {
        s_xp_online = 1;
        s_xp_players = slots - 2;
        s_xp_view = slot >= 2 ? slot : -1;
    } else {
        s_xp_online = 0;
        s_xp_players = -1;   /* read the environment again */
        s_xp_view = -2;
    }
}

static int xp_players(void) {
    if (s_xp_players < 0) {
        const char* e = getenv("TSR_EXTRA_PLAYERS");
        s_xp_players = e && e[0] ? atoi(e) : 0;
        if (s_xp_players > 2) s_xp_players = 2;
    }
    return s_xp_players;
}

/* The game tells its players' karts from its own by kart index (+0x90) <
 * player count (0x800A97E4). Six of those tests (game.toml "humans-*"
 * patches: start boost, antenna, HUD rope, a kart flag at the start) read
 * this byte instead, kept every frame = player count, plus players 3-4 in a
 * two-player race. Game RAM the game itself never uses (checked through
 * boot, menus and a race), so it is saved with the rest for rollback. */
#define XP_HUMANS 0x800AA0C0u
void tsr_online_humans_update(void) {
    uint8_t n = psx_mod_read_byte(0x800A97E4u);
    if (psx_mod_read_byte(SPLIT_SCREEN) && n == 2u && xp_players() > 0) n = (uint8_t)(2 + xp_players());
    if (psx_mod_read_byte(XP_HUMANS) != n) psx_mod_write_byte(XP_HUMANS, n);
    {   /* tests: TSR_TEST_LAPS=n laps in a race; TSR_TEST_AIDRIVE=1 the
         * game's own driver steers every kart (players' too), so a race ends
         * by itself. Game RAM, from the game's own state each frame: the
         * same on every PC of a session. */
        static int s_laps = -1, s_aidrive = -1;
        if (s_laps < 0) { const char* e = getenv("TSR_TEST_LAPS"); s_laps = e && e[0] ? atoi(e) : 0; }
        /* (=2: not player 1's kart) */
        if (s_aidrive < 0) { const char* e = getenv("TSR_TEST_AIDRIVE"); s_aidrive = e && e[0] ? atoi(e) : 0; }
        if (s_laps > 0 && psx_mod_read_byte(0x800A9E3Au) != (uint8_t)s_laps) psx_mod_write_byte(0x800A9E3Au, (uint8_t)s_laps);
        if (s_aidrive && psx_mod_read_word(0x800AA00Cu) - 18u >= 2u)
            for (uint32_t k = s_aidrive == 2 ? 1u : 0u; k < n && k < psx_mod_read_byte(XP_KART_COUNT); ++k) {
                const uint32_t f = XP_KARTS + k * XP_KART_STRIDE + 0x317u;
                if (!(psx_mod_read_byte(f) & 1u)) psx_mod_write_byte(f, (uint8_t)(psx_mod_read_byte(f) | 1u));
            }
    }
}

static void xp_ai_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (xp_players() <= 0) return;
    const uint32_t kart = cpu->gpr[4];
    if (kart < XP_KARTS || (kart - XP_KARTS) % XP_KART_STRIDE) return;
    const uint32_t k = (kart - XP_KARTS) / XP_KART_STRIDE;
    if (k < 2u || k >= 2u + (uint32_t)s_xp_players || k >= psx_mod_read_byte(XP_KART_COUNT)) return;
    /* past the line (finish position +0x316): the game's driver takes the
     * kart to the end, as for players 1-2 (their AI flag set on finishing) */
    if (psx_mod_read_byte(kart + 0x316u)) return;
    { static int s_aidrive = -1; if (s_aidrive < 0) s_aidrive = env_on("TSR_TEST_AIDRIVE"); if (s_aidrive) return; }
    if (k == 2u) s_xp_frames++;
    cpu->gpr[2] = xp_buttons((int)k - 2);
    psx_mod_finish_function();
}

/* ---- players 3 and 4: their view ------------------------------------------
 *
 * The game keeps two cameras (0x800C2F20, 0x88 bytes each, updated by
 * 0x8006B394(camera, kart)) and draws two views (0x80072BE4). A PC whose
 * player drives kart 2 or 3 draws that kart's view itself, in a sandbox
 * (psx_mod_sandbox_call): right after the game sent its frame to the GPU
 * (DrawOTag 0x8008A958 in the flip 0x8005D920, then the pad decode 0x8005E638
 * returning to 0x8005D9F0) it moves its own copy of a camera behind the kart,
 * redraws view 0 from it and sends that; then every byte of the game is put
 * back. The game's own lists are not shown on that PC. The camera copy is
 * this PC's alone: it only decides what this PC shows.
 */
#define XP_FLIP_NEXT_FN 0x8005E638u   /* called by the flip right after DrawOTag */
#define XP_FLIP_RA      0x8005D9F0u
#define XP_CAMS         0x800C2F20u
#define XP_CAM_SIZE     0x88u
#define XP_KART_AREA    0x9Fu         /* kart byte: its area (portal walk 0x8004754C) */
#define XP_CAM_FN       0x8006B394u
#define XP_CUR_CAM      0x800A9EC8u   /* word: the camera being drawn */
#define XP_CUR_AREA     0x800A9EC4u   /* byte: the current-area slot being drawn */
#define XP_AREA_TBL     0x800A9CACu   /* halfword per slot (2) */
#define XP_VIEW_INDEX   0x800A9C38u
#define XP_VIEW_SETUP   0x8004AA50u
#define XP_VIEW_ENV0    0x80063540u
#define XP_VIEW_ENV1    0x800635C8u
#define XP_DRAWENV_FN   0x800636D8u
#define XP_DRAWENVS     0x800A97D4u   /* word per view */
#define XP_BG_FN        0x800615CCu
#define XP_RENDER_FN    0x8004820Cu
#define XP_CLEAR_OT_FN  0x8008A850u
#define XP_FULL_ENV_FN  0x80063650u   /* the whole screen's environment, near the OT's end */
#define XP_HUD_FN       0x8003B8B4u
#define XP_BUF          0x800A9E34u   /* the frame's buffer */
#define XP_PRIM_PTR     0x800A9F4Cu   /* gp+0x10FC: next primitive */
static uint8_t s_xp_cam[XP_CAM_SIZE]; /* this PC's camera behind it */
static uint16_t s_xp_area;            /* the camera's current area */
static int s_xp_cam_ok;
static uint32_t s_xp_refused;

/* ---- eliminated online: the others' views ---------------------------------
 *
 * A kart out of the battle, or of the race that drops the last of every lap,
 * has 2 in its byte +0x316 (1: it finished); the game then keeps its camera on
 * it to the end. Its player may go through the views of those still in, with
 * L1 and R1: the same drawing as players 3-4's (xp_view_pass), on this PC
 * only. Nothing of the game is written, so the others' games stay the same. */
#define XP_KART_STATE 0x316u
#define BTN_L1 0x0400u
#define BTN_R1 0x0800u
#define XP_CAM_MODE   0x7Eu           /* camera byte: 0 behind the kart, 10 the finish's; a change jumps there */
#define WATCH_AFTER   90u             /* the player's own elimination is seen first */
#define WATCH_NEXT    60u             /* the watched one is out: so long, then the next */
static int s_watch = -1;              /* the kart watched, -1 this PC's own */
static uint32_t s_watch_out, s_watch_gone, s_watch_not;
static uint16_t s_watch_was;
static int watch_race(void) {         /* a race or battle of two players or more goes on */
    return psx_mod_read_byte(SPLIT_SCREEN) && psx_mod_read_word(0x800AA00Cu) - 18u >= 2u && !psx_mod_read_byte(0x800A97E8u);
}
static int watch_state(int k) { return psx_mod_read_byte(XP_KARTS + (uint32_t)k * XP_KART_STRIDE + XP_KART_STATE); }
static void watch_step(int dir) {
    const int n = psx_mod_read_byte(XP_KART_COUNT);
    int k = s_watch >= 0 ? s_watch : s_slot;
    for (int i = 0; i < n; ++i) {
        k = (k + dir + n) % n;
        if (k == s_slot || watch_state(k) == 2) continue;
        if (k != s_watch) { s_watch = k; s_xp_cam_ok = 0; s_watch_gone = 0; }
        return;
    }
}
/* once a frame, with this PC's own buttons (a bit clear: pressed) */
static void watch_tick(uint16_t buttons) {
    extern void tsr_settings_prompt(int on, int player);
    const uint16_t held = (uint16_t)~buttons, pressed = (uint16_t)(held & ~s_watch_was);
    s_watch_was = held;
    const int race = s_state == ST_PLAY && watch_race();
    const int out = race && s_slot >= 0 && s_slot < psx_mod_read_byte(XP_KART_COUNT) && watch_state(s_slot) == 2;
    if (!out) {
        /* (rollback: a frame guessed wrong may say so for a moment) */
        if (!race || ++s_watch_not > 10u) { s_watch = -1; s_watch_out = 0; tsr_settings_prompt(0, 0); }
        return;
    }
    s_watch_not = 0;
    if (++s_watch_out < WATCH_AFTER) return;
    if ((pressed & BTN_R1) || (env_on("TSR_TEST_WATCH") && s_watch_out % 100u == 0u)) {   /* test: R1 by itself */
        watch_step(1);
        if (env_on("TSR_TEST_WATCH")) { fprintf(stdout, "TSR WATCH: kart %d\n", s_watch); fflush(stdout); }
    }
    else if (pressed & BTN_L1) watch_step(-1);
    else if (s_watch >= 0) {
        s_watch_gone = watch_state(s_watch) == 2 ? s_watch_gone + 1u : 0u;
        if (s_watch_gone >= WATCH_NEXT) watch_step(1);
    }
    tsr_settings_prompt(1, s_watch < 0 ? 0 : s_watch < s_slots ? s_watch + 1 : -1);
}

static int xp_view_kart(void) {
    if (s_watch >= 0) return s_state == ST_PLAY && watch_race() ? s_watch : -1;
    extern int g_tsr_racing;   /* the race bar drawn lately (widescreen plugin) */
    if (s_xp_view == -2) { const char* e = getenv("TSR_XP_VIEW"); s_xp_view = e && e[0] ? atoi(e) : -1; }
    /* a two-player race's level (the front end is level 18-19: its split
     * flag stays set after a two-player race), from its start: the grid's
     * presentation and the countdown too (the widescreen plugin's racing
     * flag waits for the HUD: player 2's view was shown until the start) */
    if (s_xp_view < 2 || !psx_mod_read_byte(SPLIT_SCREEN) || psx_mod_read_word(0x800AA00Cu) - 18u < 2u) return -1;
    /* the race over (0x800A97E8, set when every player is past the line):
     * the game's own full-screen finish and results, as players 1-2 see */
    if (psx_mod_read_byte(0x800A97E8u)) return -1;
    if ((uint32_t)s_xp_view >= psx_mod_read_byte(XP_KART_COUNT)) return -1;
    return s_xp_view;
}

static void xp_call(struct CPUState* cpu, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2) {
    cpu->gpr[4] = a0; cpu->gpr[5] = a1; cpu->gpr[6] = a2;
    cpu->gpr[31] = XP_FLIP_RA;
    cpu->pc = 0;
    psx_dispatch_call(cpu, fn, XP_FLIP_RA);
}

/* In the sandbox: the camera moved behind kart k, the frame's drawing
 * restarted and view 0 (the bottom half) drawn from that camera, then sent. */
static int xp_view_pass(struct CPUState* cpu, void* user) {
    const uint32_t k = (uint32_t)(uintptr_t)user;
    const uint32_t cam = XP_CAMS + XP_CAM_SIZE;   /* camera 1, which view 0 draws */
    cpu->gpr[29] -= 0x400u;                       /* below the interrupted code's frame */
    if (!s_xp_cam_ok) {                           /* start from the game's camera there */
        for (uint32_t i = 0; i < XP_CAM_SIZE; ++i) s_xp_cam[i] = psx_mod_read_byte(cam + i);
        s_xp_area = psx_mod_read_half(XP_AREA_TBL + 2u);
        if (s_watch >= 0) {                       /* at once behind the kart, wherever it is */
            s_xp_cam[XP_CAM_MODE] = 1;
            s_xp_area = psx_mod_read_byte(XP_KARTS + k * XP_KART_STRIDE + XP_KART_AREA);
        }
        s_xp_cam_ok = 1;
    }
    for (uint32_t i = 0; i < XP_CAM_SIZE; ++i) psx_mod_write_byte(cam + i, s_xp_cam[i]);
    xp_call(cpu, XP_CAM_FN, cam, XP_KARTS + k * XP_KART_STRIDE, 0);
    for (uint32_t i = 0; i < XP_CAM_SIZE; ++i) s_xp_cam[i] = psx_mod_read_byte(cam + i);
    const uint32_t buf = psx_mod_read_word(XP_BUF);
    /* the frame's drawing restarted, as 0x800491DC does (without its GPU sync) */
    xp_call(cpu, XP_CLEAR_OT_FN, buf + 0x2B4u, 0x824u, 0);
    psx_mod_write_word(XP_PRIM_PTR, buf + 0x2504u);
    psx_mod_write_word(0x800A9DF8u, buf + 0x118C4u);              /* primitives' end */
    psx_mod_write_word(0x800A9DCCu, buf == 0x80193518u ? 0x801A57D0u : 0x801D768Cu);
    psx_mod_write_word(0x800A9DE4u, buf == 0x80193518u ? 0x801D768Cu : 0x801A57D0u);
    psx_mod_write_half(0x800A9BB4u, 0xFFFFu);
    psx_mod_write_word(0x800A9B10u, buf + 0x2C4u);
    { extern void tsr_native_scene_new_frame(void); tsr_native_scene_new_frame(); }
    /* as the game draws view 0 (0x80072C68..0x80072CC4); slot 1 of the
     * current-area table follows this camera (the portal walk 0x8004754C
     * moves it from area to area) */
    psx_mod_write_byte(XP_VIEW_INDEX, 0);
    psx_mod_write_byte(XP_CUR_AREA, 1);
    psx_mod_write_half(XP_AREA_TBL + 2u, s_xp_area);
    /* the walk starts from the area of the kart of slot 1 (byte +0x9F of
     * kart 1): kart k's here, or a camera in another area than kart 1's fell
     * back to kart 1's (walls, railings missing: the old frame showing) */
    psx_mod_write_byte(XP_KARTS + XP_KART_STRIDE + XP_KART_AREA,
                       psx_mod_read_byte(XP_KARTS + k * XP_KART_STRIDE + XP_KART_AREA));
    psx_mod_write_word(XP_CUR_CAM, cam);
    xp_call(cpu, XP_VIEW_SETUP, cam, 0, 0);   /* a0: the camera */
    psx_mod_write_byte(XP_VIEW_INDEX, 0);
    xp_call(cpu, XP_VIEW_ENV0, 0, 0, 0);      /* the top half's environment, at the OT head */
    xp_call(cpu, XP_VIEW_ENV1, 0, 0, 0);      /* the bottom half's (view 0), halfway down */
    xp_call(cpu, XP_DRAWENV_FN, psx_mod_read_word(XP_DRAWENVS), 0, 0);
    xp_call(cpu, XP_BG_FN, 0, 0, 0xFFu);
    xp_call(cpu, XP_RENDER_FN, 0, 0, 0);
    s_xp_area = psx_mod_read_half(XP_AREA_TBL + 2u);
    /* the HUD, as the game draws it after the views (0x80072D20): the bottom
     * half's player's part (kart 1) shows kart k, whose data is swapped into
     * kart 1's place for it (all of it put back when the sandbox ends) */
    {
        const uint32_t a = XP_KARTS + XP_KART_STRIDE, b = XP_KARTS + k * XP_KART_STRIDE;
        for (uint32_t i = 0; i < XP_KART_STRIDE; i += 4) {
            const uint32_t t = psx_mod_read_word(a + i);
            psx_mod_write_word(a + i, psx_mod_read_word(b + i));
            psx_mod_write_word(b + i, t);
        }
    }
    xp_call(cpu, XP_FULL_ENV_FN, 0, 0, 0);
    xp_call(cpu, XP_HUD_FN, 0, 0, 0);
    /* sent straight to the GPU's DMA: libgpu's DrawOTag would queue it
     * behind the game's frame, a queue that only moves on an interrupt */
    s_xp_drawing = 1;
    psx_mod_write_word(0x1F801814u, 0x04000002u);           /* GP1(04): DMA CPU -> GP0 */
    psx_mod_write_word(0x1F8010A0u, (buf + 0x2340u) & 0xFFFFFFu);
    psx_mod_write_word(0x1F8010A4u, 0);
    psx_mod_write_word(0x1F8010A8u, 0x01000401u);           /* linked list, start */
    s_xp_drawing = 0;
    return 1;
}

/* ---- local 3-4 players: the screen in quarters ---------------------------
 *
 * Players 3-4 on this PC (the main menu's count): the two-player race's
 * views become two quarters of the screen and players 3-4's are drawn into
 * the other two after the game's frame, as the online player's view above
 * (each from its own camera copy). Every quarter is a whole single-player
 * view made half as large: the focal length halved (160 -> 80), the
 * projection centred on the quarter, so with the widescreen margins each
 * quarter has the screen's own aspect (its outer side reaches into the
 * margin; the inner edge is the screen's centre, see the GL renderer's
 * side-by-side scissor). Quarters: player 1 top left, 2 top right, 3
 * bottom left (bottom right with TSR_QUAD_P3_RIGHT=1: the free quarter is
 * the other one), 4 bottom right.
 *
 * The views' rectangles (0x800A5E00 player 1's, 0x800A5E10 player 2's:
 * x0, y0, x1, y1, centre x, centre y, w, h; copied by 0x800636D8 for the
 * view drawn, to the clip globals the object culls read) become the
 * quarters; the render 0x8004820C takes the rest from them: its GTE offsets
 * (0x80089168) and scene clips (0x800124B4), and the view's prebuilt
 * drawing environment (the frame buffer's DR_ENV: its area). */
#define XP_DRAW_SEQ     0x80072BE4u
#define XP_SET_OFFSET   0x80089168u
#define XP_SCENE_CLIP   0x800124B4u
#define XP_RENDER_END   0x80049184u
#define XP_RECT_P1      0x800A5E00u
#define XP_RECT_P2      0x800A5E10u
#define XP_CLIP_X0      0x800A9F06u   /* the drawn view's rectangle (0x800636D8) */
#define XP_CLIP_Y0      0x800A9F08u
#define XP_CLIP_X1      0x800A9F0Cu
#define XP_CLIP_Y1      0x800A9F10u
#define XP_CLIP_CX      0x800A9EE8u
#define XP_CLIP_CY      0x800A9EF0u
#define XP_RACE_OVER    0x800A97E8u
#define XP_FOCAL        160u
static int s_quad_h;                  /* the focal length halved by us */
static uint8_t s_quad_cam[2][XP_CAM_SIZE];   /* players 3-4's cameras */
static uint16_t s_quad_area[2];
static int s_quad_cam_ok[2];
#define XP_MARKS      0x800D7878u
#define XP_MARKS_SIZE 256u
static uint8_t s_quad_marks[2][XP_MARKS_SIZE];
static int s_quad_marks_ok[2];
#define XP_FX_UPDATE_FN 0x800779A8u
static uint32_t s_quad_fx_flip[2];
/* The game's own split-screen rectangles (x0 y0 x1 y1 cx cy w h; PAL
 * 0 0 511 127 / 0 128 511 255, NTSC 120 lines a view): kept as the program
 * has them before the quarters change them, the quarters' height from them. */
static int16_t k_rect_p1[8] = { 0, 0, 511, 127, 256, 64, 512, 128 };
static int16_t k_rect_p2[8] = { 0, 128, 511, 255, 256, 192, 512, 128 };
static int s_rect_got;
static void xp_rect_capture(void) {
    if (s_rect_got) return;
    int16_t a[8], b[8];
    for (uint32_t i = 0; i < 8u; ++i) {
        a[i] = (int16_t)psx_mod_read_half(XP_RECT_P1 + 2u * i);
        b[i] = (int16_t)psx_mod_read_half(XP_RECT_P2 + 2u * i);
    }
    if (a[0] == 0 && a[1] == 0 && a[2] == 511 && b[1] == a[3] + 1 && b[1] >= 100 && b[1] <= 128 && b[3] == 2 * b[1] - 1) {
        memcpy(k_rect_p1, a, sizeof a); memcpy(k_rect_p2, b, sizeof b);
    }
    s_rect_got = 1;
}
static int xp_half_h(void) { return k_rect_p2[1]; }   /* a view's lines: 128 PAL, 120 NTSC */

static int xp_quad_wanted(void) {
    if (!s_xp_local || xp_players() < 1) return 0;
    if (!psx_mod_read_byte(SPLIT_SCREEN) || psx_mod_read_word(0x800AA00Cu) - 18u < 2u) return 0;
    return 1;
}

/* player p's quarter (0 top left, 1 top right, 2 bottom left, 3 bottom right) */
/* three players: player 3's quarter bottom left or (option) bottom right */
static int xp_p3_right(void) {
    static uint32_t s_at = 0xFFFFFFFFu;
    static int s_right;
    if (s_at != s_xp_flips) {   /* read once a frame */
        char v[16];
        s_right = psx_mod_option_value("toystoryracer.widescreen", "widescreen", "three_players_side", v, sizeof v) && strcmp(v, "right") == 0;
        s_at = s_xp_flips;
    }
    return s_right;
}
static int xp_quarter(int p) {
    if (p == 2 && xp_players() == 1 && xp_p3_right()) return 3;
    return p;
}

static void xp_rect_write(uint32_t a, const int16_t r[8]) {
    for (uint32_t i = 0; i < 8u; ++i)
        if ((int16_t)psx_mod_read_half(a + 2u * i) != r[i]) psx_mod_write_half(a + 2u * i, (uint16_t)r[i]);
}

/* the widescreen margin each side of the screen shows (native pixels; the
 * culls' margin, psx_mod_widescreen_x_margin, is wider) */
static int xp_reveal(void) {
    extern int ws_nw_extra(void);
    const int e = ws_nw_extra();
    return e > 0 ? e / 2 : 0;
}

static void xp_quarter_rect(int q, int16_t r[8]) {
    const int m = xp_reveal();
    const int hh = xp_half_h();
    const int qx = (q & 1) * 256, qy = (q >> 1) * hh;
    r[0] = (int16_t)qx; r[1] = (int16_t)qy; r[2] = (int16_t)(qx + 255); r[3] = (int16_t)(qy + hh - 1);
    r[4] = (int16_t)(qx + 128 + ((q & 1) ? m / 2 : -(m / 2)));   /* the quarter's centre, margin included */
    r[5] = (int16_t)(qy + hh / 2);
    r[6] = 256; r[7] = (int16_t)hh;
}

/* A view's prebuilt drawing environment (DR_ENV in each frame buffer, copied
 * into the frame by 0x80063540 / 0x800635C8 before the view is drawn): its
 * area, the rectangle r (the buffer's own origin, E5, added). */
#define XP_BUF_A 0x80193518u
#define XP_BUF_B 0x801C53D4u
/* The quarter's rectangle as the game is given it (views' table, the clip
 * globals): its whole visible span, the widescreen margin included (the
 * winner's stars are spread over it, the markers kept inside it); the
 * drawing environment keeps the quarter's own area. */
static void xp_quarter_rect_wide(int q, int16_t r[8]) {
    xp_quarter_rect(q, r);
    const int m = xp_reveal();
    if (q & 1) r[2] = (int16_t)(511 + m); else r[0] = (int16_t)(-m);
    r[6] = (int16_t)(r[2] - r[0] + 1);
}

static void xp_env_patch(uint32_t off, const int16_t r[8]) {
    const uint32_t bufs[2] = { XP_BUF_A, XP_BUF_B };
    for (int i = 0; i < 2; ++i) {
        const uint32_t pkt = bufs[i] + off;
        const uint32_t e5 = psx_mod_read_word(pkt + 12u);
        if ((psx_mod_read_word(pkt + 4u) >> 24) != 0xE3u || (psx_mod_read_word(pkt + 8u) >> 24) != 0xE4u ||
            (e5 >> 24) != 0xE5u) continue;
        const uint32_t bx = e5 & 0x7FFu, by = (e5 >> 11) & 0x7FFu;
        const uint32_t x0 = bx + (uint32_t)r[0], y0 = by + (uint32_t)r[1];
        const uint32_t x1 = bx + (uint32_t)r[2], y1 = by + (uint32_t)r[3];
        psx_mod_write_word(pkt + 4u, 0xE3000000u | ((y0 & 0x1FFu) << 10) | (x0 & 0x3FFu));
        psx_mod_write_word(pkt + 8u, 0xE4000000u | ((y1 & 0x1FFu) << 10) | (x1 & 0x3FFu));
    }
}
#define XP_ENV_P1 0x23C4u   /* view 1's (player 1) */
#define XP_ENV_P2 0x2404u   /* view 0's (player 2) */

/* The game's own views this frame (players 1-2's quarters): where their
 * packets start and the quarter's visible span (native x), for the
 * widescreen plugin's particles (the winner's stars). */
static uint32_t s_qv_start[2];
static int s_qv_lo[2], s_qv_hi[2], s_qv_n;
static int s_in_quad_pass;
/* The views' particles (0x800D7878, 16 of 16 bytes: x in 16ths at +0, the
 * view at +15) are placed once, at the race's load, over the screen's
 * width (0..511), and then only wander a little, wrapped at their view's
 * rectangle's edges: in a quarter they stayed in its right or left part.
 * Spread evenly over the view's rectangle when its stars or snow start. */
static void xp_spread(uint8_t* t, int i, int j, int n, int x0, int w) {   /* the view's j-th of n */
    const int step = w / n > 0 ? w / n : 1;
    const int x = (x0 + j * w / n + (i * 13) % step) * 16;
    t[i * 16] = (uint8_t)(x & 0xFF);
    t[i * 16 + 1] = (uint8_t)((x >> 8) & 0xFF);
}
static void xp_spread_main(int view) {
    const uint32_t rect = psx_mod_read_word(0x800A97DCu + 4u * (uint32_t)view);
    if (rect < 0x80000000u || rect >= 0x80200000u) return;
    const int x0 = (int16_t)psx_mod_read_half(rect), x1 = (int16_t)psx_mod_read_half(rect + 4u);
    int n = 0, j = 0;
    for (int i = 0; i < 16; ++i) n += psx_mod_read_byte(XP_MARKS + 16u * (uint32_t)i + 15u) == (uint32_t)view;
    for (int i = 0; i < 16; ++i) {
        if (psx_mod_read_byte(XP_MARKS + 16u * (uint32_t)i + 15u) != (uint32_t)view) continue;
        uint8_t t[256];
        xp_spread(t, i, j++, n, x0, x1 - x0 + 1);
        psx_mod_write_byte(XP_MARKS + 16u * (uint32_t)i, t[i * 16]);
        psx_mod_write_byte(XP_MARKS + 16u * (uint32_t)i + 1u, t[i * 16 + 1]);
    }
}
static void xp_quarter_rect_wide(int q, int16_t r[8]);
static int xp_quarter(int p);
static void xp_spread_slot(int slot) {
    int16_t r[8];
    xp_quarter_rect_wide(xp_quarter(2 + slot), r);
    int n = 0, j = 0;
    for (int i = 0; i < 16; ++i) n += s_quad_marks[slot][i * 16 + 15] == 1u;
    for (int i = 0; i < 16; ++i)
        if (s_quad_marks[slot][i * 16 + 15] == 1u) xp_spread(s_quad_marks[slot], i, j++, n, r[0], r[2] - r[0] + 1);
}

static void xp_draw_seq_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    s_qv_n = 0;
    const int was = s_quad;
    s_quad = xp_quad_wanted();
    if (s_quad) {
        xp_rect_capture();
        int16_t r[8];
        xp_quarter_rect(xp_quarter(0), r); xp_env_patch(XP_ENV_P1, r);
        xp_quarter_rect_wide(xp_quarter(0), r); xp_rect_write(XP_RECT_P1, r);
        xp_quarter_rect(xp_quarter(1), r); xp_env_patch(XP_ENV_P2, r);
        xp_quarter_rect_wide(xp_quarter(1), r); xp_rect_write(XP_RECT_P2, r);
        static int8_t s_kind[2] = { -1, -1 };
        static uint32_t s_state;
        static uint8_t s_fin[2];
        const uint32_t state = psx_mod_read_word(0x800AA00Cu);
        const int start = state != s_state || !was;
        s_state = state;
        if (start) for (int i = 0; i < 2; ++i) s_quad_marks_ok[i] = s_sign_ok[i] = 0;   /* a new race: theirs anew */
        for (int v = 0; v < 2; ++v) {
            const int8_t kind = (int8_t)psx_mod_read_byte(0x800A9D3Cu + (uint32_t)v);
            if (start || (s_kind[v] == -1 && kind != -1)) xp_spread_main(v);
            s_kind[v] = kind;
        }
        for (int i = 0; i < 2; ++i) {
            const uint8_t fin = (uint8_t)psx_mod_read_byte(XP_KARTS + (2u + (uint32_t)i) * XP_KART_STRIDE + 0x316u);
            if (s_quad_marks_ok[i] && fin && !s_fin[i]) xp_spread_slot(i);
            s_fin[i] = fin;
        }
    } else if (was) {
        xp_rect_write(XP_RECT_P1, k_rect_p1); xp_env_patch(XP_ENV_P1, k_rect_p1);
        xp_rect_write(XP_RECT_P2, k_rect_p2); xp_env_patch(XP_ENV_P2, k_rect_p2);
        for (int i = 0; i < 2; ++i) s_quad_cam_ok[i] = s_quad_marks_ok[i] = 0;
    }
}

static int xp_from_render(const struct CPUState* cpu) {
    return cpu->gpr[31] >= XP_RENDER_FN && cpu->gpr[31] < XP_RENDER_END;
}

int tsr_quad_span(uint32_t a, int *lo, int *hi) {
    if (!s_quad) return 0;
    int found = -1;
    for (int i = 0; i < s_qv_n; ++i) if (a >= s_qv_start[i]) found = i;
    if (found < 0) return 0;
    *lo = s_qv_lo[found]; *hi = s_qv_hi[found];
    return 1;
}
/* Online each PC shows its own half of the split screen on the whole screen
 * (tsr_online_list_hook): the rows above and below the half show too. The
 * object culls (karts, crates, shadows, smoke, marks) went by the half's own
 * rows: with the camera tilted, a crate still well on the screen was dropped
 * as soon as it left them. Their rectangle gets the whole screen's rows about
 * the view's centre, on every PC and for both views alike (the same game). */
static void online_open_rows(void) {
    if (s_view < 0 || !psx_mod_read_byte(SPLIT_SCREEN)) return;
    int last = 0;
    for (uint32_t v = 0; v < 2u; ++v) {
        const uint32_t rect = psx_mod_read_word(VIEW_TABLE + 4u * v);
        if ((rect >> 24) != 0x80u) return;
        const int b = (int16_t)psx_mod_read_half(rect + 6u);
        if (b > last) last = b;
    }
    const int half = (last + 1) / 2, cy = (int16_t)psx_mod_read_half(XP_CLIP_CY);
    if ((int16_t)psx_mod_read_half(XP_CLIP_Y0) > cy - half) psx_mod_write_half(XP_CLIP_Y0, (uint16_t)(int16_t)(cy - half));
    if ((int16_t)psx_mod_read_half(XP_CLIP_Y1) < cy + half) psx_mod_write_half(XP_CLIP_Y1, (uint16_t)(int16_t)(cy + half));
}

static void xp_render_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    if (!s_quad) { online_open_rows(); return; }
    if (!s_in_quad_pass && s_qv_n < 2) {
        const int cx = (int16_t)psx_mod_read_half(XP_CLIP_CX), m = xp_reveal();
        s_qv_start[s_qv_n] = psx_mod_read_word(0x800A9F4Cu);
        s_qv_lo[s_qv_n] = cx < 256 ? -m : 256;
        s_qv_hi[s_qv_n] = cx < 256 ? 255 : 511 + m;
        s_qv_n++;
    }
    gte_write_ctrl(cpu, 26, XP_FOCAL / 2u);
    s_quad_h = 1;
    xp_ranks_fake();
    /* The object culls (karts, crates: 0x80042420 ...) project with the
     * game's own focal length, twice the quarter's: their screen edges
     * would cut objects still well inside the quarter. Open them (the
     * renderer's scissor keeps each quarter to its own area); 0x800636D8
     * writes them again for the next view. */
    psx_mod_write_half(XP_CLIP_X0, (uint16_t)(int16_t)-2048);
    psx_mod_write_half(XP_CLIP_X1, 2047u);
    psx_mod_write_half(XP_CLIP_Y0, (uint16_t)(int16_t)-2048);
    psx_mod_write_half(XP_CLIP_Y1, 2047u);
}

/* The markers' projection 0x80052D54(x, y, z, view): camera [view] and the
 * centre of view table [view], the game's focal length (160). Quarters:
 * the camera being drawn (0x800A9EC8), the quarter's centre (the clip
 * globals) and half the focal length (the quarters' GTE H). Outputs: the
 * offsets 0x800A9E84 / 0x800A9E8C, the screen position 0x800A9D88 / 8C. */
#define XP_PROJECT_FN 0x80052D54u
static uint32_t s_vt[2];
static int s_vt_saved;
static void xp_vt_restore(void) {   /* (the view table back, the frame drawn) */
    if (!s_vt_saved) return;
    psx_mod_write_word(0x800A97DCu, s_vt[0]);
    psx_mod_write_word(0x800A97E0u, s_vt[1]);
    s_vt_saved = 0;
}
/* The game's own projection runs (its result is what the markers' drawing
 * goes by); for it, camera [view]'s first two matrix rows are halved (half
 * the focal length: the quarters' GTE H) and view table [view] is the
 * quarter being drawn (its centre; the drawer 0x80079544 keeps the marker
 * inside it). Put back at the next projection, the HUD, the flip. */
static int16_t s_pm_rows[6];
static uint32_t s_pm_cam;   /* 0: nothing to put back */
static void xp_project_restore(void) {
    if (s_pm_cam) {
        for (uint32_t i = 0; i < 6u; ++i) psx_mod_write_half(s_pm_cam + 2u * i, (uint16_t)s_pm_rows[i]);
        s_pm_cam = 0;
    }
    xp_vt_restore();
}
static void xp_project_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    xp_project_restore();
    xp_rank_text_restore();   /* the last marker's text, before the next marker's arrow */
    if (!s_quad || !s_quad_h) return;
    const uint32_t idx = cpu->gpr[7];
    if (idx > 1u) return;
    const uint32_t cam = XP_CAMS + idx * XP_CAM_SIZE;
    for (uint32_t i = 0; i < 6u; ++i) {
        s_pm_rows[i] = (int16_t)psx_mod_read_half(cam + 2u * i);
        psx_mod_write_half(cam + 2u * i, (uint16_t)(int16_t)(s_pm_rows[i] / 2));
    }
    s_pm_cam = cam;
    const uint32_t e = 0x800A97DCu + 4u * idx;
    const uint32_t rect = psx_mod_read_half(XP_RECT_P1 + 8u) == psx_mod_read_half(XP_CLIP_CX)
                       && psx_mod_read_half(XP_RECT_P1 + 10u) == psx_mod_read_half(XP_CLIP_CY) ? XP_RECT_P1 : XP_RECT_P2;
    if (psx_mod_read_word(e) != rect) {
        if (!s_vt_saved) { s_vt[0] = psx_mod_read_word(0x800A97DCu); s_vt[1] = psx_mod_read_word(0x800A97E0u); s_vt_saved = 1; }
        psx_mod_write_word(e, rect);
    }
}

static void xp_set_offset_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0 || !s_quad || !xp_from_render(cpu)) return;
    cpu->gpr[4] = (uint32_t)(int32_t)(int16_t)psx_mod_read_half(XP_CLIP_CX);
    cpu->gpr[5] = (uint32_t)(int32_t)(int16_t)psx_mod_read_half(XP_CLIP_CY);
}

static void xp_scene_clip_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0 || !s_quad || !xp_from_render(cpu)) return;
    const int m = psx_mod_widescreen_x_margin() > 0 ? (int)psx_mod_widescreen_x_margin() : 0;
    cpu->gpr[4] = (uint32_t)((int)(int16_t)psx_mod_read_half(XP_CLIP_X0) - m);       /* x from */
    cpu->gpr[5] = (uint32_t)((int)(int16_t)psx_mod_read_half(XP_CLIP_X1) + 1 + m);   /* x to */
    cpu->gpr[6] = (uint32_t)(int)(int16_t)psx_mod_read_half(XP_CLIP_Y0);
    cpu->gpr[7] = (uint32_t)((int)(int16_t)psx_mod_read_half(XP_CLIP_Y1) + 1);
}

/* the views drawn: the whole screen's environment (the HUD) at the game's focal length */
static void xp_full_env_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0 || !s_quad_h) return;
    xp_project_restore();
    xp_ranks_restore();
    gte_write_ctrl(cpu, 26, XP_FOCAL);
    s_quad_h = 0;
}

/* In the sandbox: player p's view (kart p) drawn into its quarter, from its
 * own camera copy, as the online player's view (xp_view_pass), then sent. */
/* The markers over the other karts (and the arrows to those off screen):
 * worked out while a view is drawn (0x80077FC0, per kart) into a table of
 * 16 screen positions (0x800D7878, 16 bytes each, +15 the view), drawn the
 * next frame (0x80077DE8). A quarter's pass runs in the sandbox, which
 * throws its table away: kept here per quarter, put back for its next pass. */

static void xp_kart_swap(uint32_t a, uint32_t b) {
    const uint32_t pa = XP_KARTS + a * XP_KART_STRIDE, pb = XP_KARTS + b * XP_KART_STRIDE;
    for (uint32_t i = 0; i < XP_KART_STRIDE; i += 4u) {
        const uint32_t t = psx_mod_read_word(pa + i);
        psx_mod_write_word(pa + i, psx_mod_read_word(pb + i));
        psx_mod_write_word(pb + i, t);
    }
}


/* The sections' per-view caches (0x80040A8C: a best-fit block of a0 + 4
 * rounded halfwords from the 28000-byte heap 0x800ACB30, owner a1, header
 * +0 used, +2 size in halfwords, +4 owner, *owner = block + 8, body zeroed).
 * Players 3-4's views start from player 1-2's lists, so each of their passes
 * swaps most of the visible sections and the game's heap walk, once per
 * section, costs milliseconds where many rooms show (the attic stairs). Their
 * passes are undone afterwards, so there the blocks come from a scratch area,
 * one after the other, reset each pass. */
#define XP_CACHE_ALLOC  0x80040A8Cu
#define XP_SCRATCH_SIZE 0x20000u
static uint32_t s_xp_scratch, s_xp_scratch_used;
static int s_xp_quad_render;
static void xp_cache_alloc_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (!s_xp_quad_render) return;
    if (!s_xp_scratch) s_xp_scratch = psx_mod_memory_alloc(XP_SCRATCH_SIZE, 16u);   /* first use: in a race */
    if (!s_xp_scratch) return;
    const uint32_t owner = cpu->gpr[5];
    const uint32_t n = ((((uint32_t)(int16_t)cpu->gpr[4] + 1u) & 0xFFFEu) + 4u) & 0xFFFFu;   /* halfwords */
    if (s_xp_scratch_used + n * 2u > XP_SCRATCH_SIZE) return;   /* full: the game's own */
    const uint32_t b = s_xp_scratch + s_xp_scratch_used;
    s_xp_scratch_used += n * 2u;
    psx_mod_write_half(b, 1u);
    psx_mod_write_half(b + 2u, n);
    psx_mod_write_word(b + 4u, owner);
    psx_mod_write_word(owner, b + 8u);
    for (uint32_t i = 0; i < (n - 4u) / 2u; ++i) psx_mod_write_word(b + 8u + 4u * i, 0u);
    cpu->gpr[2] = b;
    psx_mod_finish_function();
}
static int xp_quad_pass(struct CPUState* cpu, void* user) {
    const int p = (int)(uintptr_t)user;
    s_in_quad_pass = 1;
    const uint32_t k = (uint32_t)p, slot = (uint32_t)(p - 2);
    const uint32_t cam = XP_CAMS + XP_CAM_SIZE;   /* camera 1, which view 0 draws */
    cpu->gpr[29] -= 0x400u;
    const uint8_t area1 = psx_mod_read_byte(XP_KARTS + XP_KART_STRIDE + XP_KART_AREA);
    if (!s_quad_cam_ok[slot]) {
        for (uint32_t i = 0; i < XP_CAM_SIZE; ++i) s_quad_cam[slot][i] = psx_mod_read_byte(cam + i);
        s_quad_area[slot] = psx_mod_read_half(XP_AREA_TBL + 2u);
        s_quad_cam_ok[slot] = 1;
    }
    for (uint32_t i = 0; i < XP_CAM_SIZE; ++i) psx_mod_write_byte(cam + i, s_quad_cam[slot][i]);
    /* the camera follows its kart through the track's areas (slot 1 of the
     * current-area table, walked from kart 1's area): its own, before it moves */
    psx_mod_write_half(XP_AREA_TBL + 2u, s_quad_area[slot]);
    psx_mod_write_byte(XP_KARTS + XP_KART_STRIDE + XP_KART_AREA,
                       psx_mod_read_byte(XP_KARTS + k * XP_KART_STRIDE + XP_KART_AREA));
    extern void tsr_native_scene_camera_key(uint32_t key);
    tsr_native_scene_camera_key(0xC0000000u + k);   /* its own camera easing, not player 2's */
    /* paused (0x800A9C60, the race's clock stopped, 0x80061698): its camera
     * and particles stay, as players 1-2's */
    const int moved = psx_mod_read_half(0x800A9C60u) == 0;
    if (moved) xp_call(cpu, XP_CAM_FN, cam, XP_KARTS + k * XP_KART_STRIDE, 0);
    for (uint32_t i = 0; i < XP_CAM_SIZE; ++i) s_quad_cam[slot][i] = psx_mod_read_byte(cam + i);
    const uint32_t buf = psx_mod_read_word(XP_BUF);
    xp_call(cpu, XP_CLEAR_OT_FN, buf + 0x2B4u, 0x824u, 0);
    psx_mod_write_word(XP_PRIM_PTR, buf + 0x2504u);
    psx_mod_write_word(0x800A9DF8u, buf + 0x118C4u);
    psx_mod_write_word(0x800A9DCCu, buf == 0x80193518u ? 0x801A57D0u : 0x801D768Cu);
    psx_mod_write_word(0x800A9DE4u, buf == 0x80193518u ? 0x801D768Cu : 0x801A57D0u);
    psx_mod_write_half(0x800A9BB4u, 0xFFFFu);
    psx_mod_write_word(0x800A9B10u, buf + 0x2C4u);
    { extern void tsr_native_scene_new_frame(void); tsr_native_scene_new_frame(); }
    psx_mod_write_byte(XP_VIEW_INDEX, 0);
    psx_mod_write_byte(XP_CUR_AREA, 1);
    psx_mod_write_half(XP_AREA_TBL + 2u, s_quad_area[slot]);
    psx_mod_write_byte(XP_KARTS + XP_KART_STRIDE + XP_KART_AREA,
                       psx_mod_read_byte(XP_KARTS + k * XP_KART_STRIDE + XP_KART_AREA));
    psx_mod_write_word(XP_CUR_CAM, cam);
    { int16_t r[8]; xp_quarter_rect(xp_quarter(p), r); xp_env_patch(XP_ENV_P2, r);
      xp_quarter_rect_wide(xp_quarter(p), r); xp_rect_write(XP_RECT_P2, r); }   /* view 0's: the quarter */
    xp_call(cpu, XP_VIEW_SETUP, cam, 0, 0);
    psx_mod_write_byte(XP_VIEW_INDEX, 0);
    xp_call(cpu, XP_VIEW_ENV0, 0, 0, 0);
    xp_call(cpu, XP_VIEW_ENV1, 0, 0, 0);
    xp_call(cpu, XP_DRAWENV_FN, psx_mod_read_word(XP_DRAWENVS), 0, 0);
    xp_call(cpu, XP_BG_FN, 0, 0, 0xFFu);
    /* The kart markers (and the rank over the leader) are worked out per
     * kart while the view is drawn: kart index == the drawn view (byte
     * 0x800A9EC4) is the view's own, no marker over it. Player 2's view is
     * view 1: this kart takes kart 1's place for the drawing (sandboxed). */
    psx_mod_write_byte(0x800A9EC4u, 1u);
    xp_kart_swap(1u, k);
    psx_mod_write_byte(XP_KARTS + XP_KART_STRIDE + 0x90u, 1u);
    psx_mod_write_byte(XP_KARTS + k * XP_KART_STRIDE + 0x90u, (uint8_t)k);
    psx_mod_write_byte(XP_KARTS + k * XP_KART_STRIDE + XP_KART_AREA, area1);   /* player 2's kart: its own area */
    {   /* the karts' race positions (a byte each, by kart): swapped with them */
        const uint8_t r1 = psx_mod_read_byte(0x800BE0F9u), rk = psx_mod_read_byte(0x800BE0F8u + k);
        psx_mod_write_byte(0x800BE0F9u, rk);
        psx_mod_write_byte(0x800BE0F8u + k, r1);
    }
    if (!s_quad_marks_ok[slot]) {   /* its own particles: the game's, all its view's, spread over the quarter */
        for (uint32_t i = 0; i < XP_MARKS_SIZE; ++i)
            s_quad_marks[slot][i] = psx_mod_read_byte(XP_MARKS + i);   /* half of them view 1's: as many as a view of the game's */
        xp_spread_slot(slot);
    }
    for (uint32_t i = 0; i < XP_MARKS_SIZE; ++i) psx_mod_write_byte(XP_MARKS + i, s_quad_marks[slot][i]);
    /* the view's particles (the stars of a player past the line, snow):
     * the game moves and spawns them once a frame for its two views
     * (0x800779A8, view 1's kind from kart 1, here this player's) */
    if (moved && s_xp_flips != s_quad_fx_flip[slot]) {
        s_quad_fx_flip[slot] = s_xp_flips;
        xp_call(cpu, XP_FX_UPDATE_FN, 0, 0, 0);
    }
    s_xp_quad_render = 1; s_xp_scratch_used = 0;
    xp_call(cpu, XP_RENDER_FN, 0, 0, 0);
    s_xp_quad_render = 0;
    xp_project_restore();
    xp_ranks_restore();
    for (uint32_t i = 0; i < XP_MARKS_SIZE; ++i) s_quad_marks[slot][i] = psx_mod_read_byte(XP_MARKS + i);
    s_quad_marks_ok[slot] = 1;
    s_in_quad_pass = 0;
    s_quad_area[slot] = psx_mod_read_half(XP_AREA_TBL + 2u);
    tsr_native_scene_camera_key(0);
    gte_write_ctrl(cpu, 26, XP_FOCAL);
    s_quad_h = 0;
    s_xp_drawing = 1;
    psx_mod_write_word(0x1F801814u, 0x04000002u);
    psx_mod_write_word(0x1F8010A0u, (buf + 0x2340u) & 0xFFFFFFu);
    psx_mod_write_word(0x1F8010A4u, 0);
    psx_mod_write_word(0x1F8010A8u, 0x01000401u);
    s_xp_drawing = 0;
    return 1;
}

/* Three players: the bar across the middle (the rope, the faces sliding on
 * it, the flags with the laps and places), drawn by the widescreen plugin's
 * bar code, goes the same size to the middle of the free bottom quarter in
 * the quarters' HUD, and off the screen in the game's own frame under them
 * (paused too). */
int tsr_quad_bar_offset(int* dx, int* dy, int* from_left) {
    if (!s_quad || xp_players() != 1) return 0;
    int x = 0, y = 640;   /* below the screen (within the GPU's 11-bit coordinates) */
    if (from_left) *from_left = 0;
    if (s_quad_hud) {
        /* the free quarter on the left: the bar slides in from the left */
        if (from_left) *from_left = xp_quarter(2) == 3;
        int16_t r[8];
        xp_quarter_rect(xp_quarter(2) == 2 ? 3 : 2, r);
        x = r[4] - 256; y = r[5] - xp_half_h();
    }
    if (dx) *dx = x;
    if (dy) *dy = y;
    return 1;
}

/* Players 3-4's Etch A Sketch (the wrong-way sign, sliding in by kart+806):
 * the HUD draws players 1-2's only (0x8003BADC, under the same conditions as
 * here), and only their karts' sign is worked out (0x8007EDA8 from the kart
 * update 0x80073xxx, for the views' karts). Here, in the sandbox, each frame:
 * the kart's sign (+806, +686 the arrow's smoothed direction) from our copy,
 * worked out, kept; then drawn as player 2's (kart+0x90 = 1, camera 1 = its
 * own quarter's camera, which the arrow turns by) and moved. */
#define XP_SIGN_FN 0x8007EDA8u
static void xp_quad_sketches(struct CPUState* cpu) {
    if (!psx_mod_read_byte(0x800A958Bu) || psx_mod_read_byte(0x800A97E9u) || psx_mod_read_half(0x800A9C60u) ||
        !psx_mod_read_byte(0x800A9E90u) || psx_mod_read_word(0x800AA00Cu) - 18u < 2u)
        return;
    int drawn = 1;   /* 0x8003BA50: the race over, only while the results wait */
    if (psx_mod_read_byte(0x800A97E8u)) {
        const int16_t w = (int16_t)psx_mod_read_half(0x800A9CF2u);
        drawn = w == 0 || (w == 1 && (int32_t)psx_mod_read_word(0x800A97A0u) < 50);
    }
    if (!drawn) return;
    for (int p = 2; p < 2 + xp_players() && p < (int)psx_mod_read_byte(XP_KART_COUNT); ++p) {
        const uint32_t kart = XP_KARTS + (uint32_t)p * XP_KART_STRIDE;
        const int slot = p - 2;
        if (!s_sign_ok[slot]) { s_sign[slot] = 0; s_sign_dir[slot] = psx_mod_read_half(kart + 686u); s_sign_ok[slot] = 1; }
        psx_mod_write_byte(kart + 806u, (uint8_t)s_sign[slot]);
        psx_mod_write_half(kart + 686u, s_sign_dir[slot]);
        xp_call(cpu, XP_SIGN_FN, kart, 0, 0);
        s_sign[slot] = (int8_t)psx_mod_read_byte(kart + 806u);
        s_sign_dir[slot] = psx_mod_read_half(kart + 686u);
        if (!s_sign[slot] || psx_mod_read_byte(kart + 790u) || !s_quad_cam_ok[slot]) continue;
        for (uint32_t i = 0; i < XP_CAM_SIZE; ++i) psx_mod_write_byte(XP_CAMS + XP_CAM_SIZE + i, s_quad_cam[p - 2][i]);
        psx_mod_write_byte(kart + 0x90u, 1);
        s_sketch_extra = xp_quarter(p);
        xp_call(cpu, SKETCH_FN, kart, 0, 0);
        sketch_flush();
        s_sketch_extra = -1;
    }
}

/* In the sandbox, after the quarters: the game's HUD again on top (the bar
 * across the middle, the players' parts next to it, which the bottom
 * quarters covered; its bar draws every player's face, players 3-4's too:
 * game.toml humans-*), from the game's own state (the cameras as the game
 * has them: the quarters' passes borrow camera 1). */
static int xp_quad_hud_pass(struct CPUState* cpu, void* user) {
    (void)user;
    cpu->gpr[29] -= 0x400u;
    const uint32_t buf = psx_mod_read_word(XP_BUF);
    xp_call(cpu, XP_CLEAR_OT_FN, buf + 0x2B4u, 0x824u, 0);
    psx_mod_write_word(XP_PRIM_PTR, buf + 0x2504u);
    psx_mod_write_word(0x800A9DF8u, buf + 0x118C4u);
    psx_mod_write_word(0x800A9DCCu, buf == 0x80193518u ? 0x801A57D0u : 0x801D768Cu);
    psx_mod_write_word(0x800A9DE4u, buf == 0x80193518u ? 0x801D768Cu : 0x801A57D0u);
    psx_mod_write_half(0x800A9BB4u, 0xFFFFu);
    psx_mod_write_word(0x800A9B10u, buf + 0x2C4u);
    s_quad_hud = 1;
    xp_call(cpu, XP_FULL_ENV_FN, 0, 0, 0);
    xp_call(cpu, XP_HUD_FN, 0, 0, 0);
    sketch_flush();
    xp_quad_sketches(cpu);
    s_quad_hud = 0;
    {   /* the vertical divider between the left and right quarters, like the
         * game's horizontal one (a black 4-pixel rectangle), at the end of
         * the ordering table: drawn first, under the HUD. Its packet sits at
         * the very end of the primitive buffer, where the game's own packets
         * (and the widescreen plugin's marks on them: PAUSA is moved to the
         * right edge) never are. */
        const uint32_t p = psx_mod_read_word(0x800A9DF8u) - 16u, ot = buf + 0x2340u;
        if (psx_mod_read_word(XP_PRIM_PTR) <= p) {
            psx_mod_write_word(p + 4u, 0x60000000u);
            psx_mod_write_word(p + 8u, 254u);
            psx_mod_write_word(p + 12u, ((uint32_t)(2 * xp_half_h()) << 16) | 4u);
            const uint32_t ott = psx_mod_read_word(ot);
            psx_mod_write_word(p, (3u << 24) | (ott & 0x00FFFFFFu));
            psx_mod_write_word(ot, (ott & 0xFF000000u) | (p & 0x00FFFFFFu));
            psx_mod_tag_hud_primitive(p, 0);
        }
    }
    s_xp_drawing = 1;
    psx_mod_write_word(0x1F801814u, 0x04000002u);
    psx_mod_write_word(0x1F8010A0u, (buf + 0x2340u) & 0xFFFFFFu);
    psx_mod_write_word(0x1F8010A4u, 0);
    psx_mod_write_word(0x1F8010A8u, 0x01000401u);
    s_xp_drawing = 0;
    return 1;
}

/* The screen transition's star (ten flat quads, the frame's last packets,
 * see the widescreen plugin's star_wipe_widen): drawn again over the
 * quarters, from its first packet to the end of the game's list. */
static uint32_t xp_star_find(void) {
    const uint32_t cur = psx_mod_read_word(0x800A9F4Cu);
    for (uint32_t a = cur - 10u * 24u; a + 0x4000u >= cur && a >= 0x80010000u; a -= 4u) {
        int ok = 1;
        for (uint32_t i = 0; i < 10u && ok; ++i) {
            const uint32_t p = a + i * 24u, q = i + 1u < 10u ? p + 24u : a;
            if ((psx_mod_read_word(p) >> 24) != 5u || (psx_mod_read_word(p + 4u) >> 24) != 0x28u) ok = 0;
            else if (psx_mod_read_word(p + 16u) != psx_mod_read_word(q + 8u) ||
                     psx_mod_read_word(p + 20u) != psx_mod_read_word(q + 12u)) ok = 0;
        }
        if (ok) return a;
    }
    return 0;
}
/* the first packet, in the frame's drawing order (its OT chain), of the
 * clouds or the star; else the star */
static uint32_t s_over_rest[8]; static int s_over_rest_n;   /* the lists after the overlay's */
/* The star's ten quads go into one OT slot one by one, so the list runs
 * from the last one down to the first and on to the clouds of the sky
 * around the star (drawn after them in the same slot): drawn again from the
 * last quad. */
static uint32_t xp_overlay_find(uint32_t star) {
    s_over_rest_n = 0;
    if (!star) return 0;
    const uint32_t last = star + 9u * 24u;
    uint32_t p = last;
    for (int n = 0; n < 16 && p >= 0x80000000u && p < 0x80200000u; ++n) {
        if (p == star) return last;
        const uint32_t t = psx_mod_read_word(p);
        if ((t & 0xFFFFFFu) == 0xFFFFFFu) break;
        p = 0x80000000u | (t & 0xFFFFFFu);
    }
    return star;
}
static int xp_star_pass(struct CPUState* cpu, void* user) {
    (void)cpu;
    const uint32_t first = (uint32_t)(uintptr_t)user;
    /* the whole screen to draw in (the passes left the last quarter's
     * area and offset): a little list of its own in front, past the
     * frame's packets */
    uint32_t start = first;
    {
        const uint32_t buf = psx_mod_read_word(XP_BUF), cur = psx_mod_read_word(0x800A9F4Cu);
        const uint32_t e5 = psx_mod_read_word(buf + XP_ENV_P1 + 12u);
        if ((e5 >> 24) == 0xE5u && cur >= 0x80000000u && cur + 16u < 0x80200000u) {
            const uint32_t bx = e5 & 0x7FFu, by = (e5 >> 11) & 0x7FFu;
            psx_mod_write_word(cur, (3u << 24) | (first & 0xFFFFFFu));
            psx_mod_write_word(cur + 4u, 0xE3000000u | ((by & 0x1FFu) << 10) | (bx & 0x3FFu));
            psx_mod_write_word(cur + 8u, 0xE4000000u | (((by + 255u) & 0x1FFu) << 10) | ((bx + 511u) & 0x3FFu));
            psx_mod_write_word(cur + 12u, e5);
            start = cur;
        }
    }
    s_xp_drawing = 1;
    for (int k = -1; k < s_over_rest_n; ++k) {
        psx_mod_write_word(0x1F801814u, 0x04000002u);
        psx_mod_write_word(0x1F8010A0u, (k < 0 ? start : s_over_rest[k]) & 0xFFFFFFu);
        psx_mod_write_word(0x1F8010A4u, 0);
        psx_mod_write_word(0x1F8010A8u, 0x01000401u);
    }
    s_xp_drawing = 0;
    return 1;
}

/* ---- players 3 and 4: their characters ------------------------------------
 *
 * On the two-player character select (its cursors move in 0x8006E63C, every
 * frame; 0x8006F9BC then writes players 1-2's characters to 0x800A97F0, from
 * the cursors through the select's order 0x800A592C) players 3-4 pick theirs with
 * Left/Right (Triangle: back to the game's own pick). The picks live in game
 * RAM the game does not use, changed only from inside the game's own select
 * function, so every PC makes the same ones (and a rollback replays them).
 * Karts 3-4 get their players' picks when the race inits them (below). The picks
 * are shown under the select by every PC, drawn in a sandbox after the
 * game's frame (the game's text drawer, its state put back). */
#define XP_PICK       0x800AA0C8u   /* byte per player 3-4: character + 1, 0 = the game's own */
#define XP_PREV       0x800AA0BCu   /* halfword per player 3-4: the buttons the select saw last */
#define XP_READY      0x800AA0CAu   /* byte per player 3-4: their character confirmed */
#define XP_P_READY    0x800A9E5Au   /* byte per player 1-2: their character confirmed (the game's) */
#define XP_CAN_PICK   0x8006F8CCu   /* (player): may players 1-2 confirm their cursor's character */
#define XP_SEL_INIT   0x8006F6F0u   /* (players): the select starts (players 1-2's confirmations cleared) */
#define XP_KART_INIT  0x800667E8u
#define XP_CHARSEL    0x8006E63Cu   /* a player's cursor on the select (also the pause menu: level test) */
#define XP_P_CHARS    0x800A97F0u   /* players 1-2's characters */
#define XP_NAMES      0x8009D1B0u   /* six name pointers (languages) per character */
#define XP_NCHARS     12
#define XP_CHAR_SKIP  10            /* never drawn by the game's own pick either */
#ifndef XP_PROMPT_RISE
#define XP_PROMPT_RISE 52          /* lines from a spot's camera target (the head) up to the prompt's middle */
#define XP_PROMPT_DROP 24          /* lines from the feet down to the prompt's middle */
#define XP_PROMPT_STACK 50         /* lines between player 1's (2's) prompt and player 3's (4's) on one character */
#endif
static uint32_t s_xp_flips;                        /* frames shown (the flip hook) */
static uint32_t s_xp_charsel_seen = 0x80000000u;   /* s_xp_flips of the last select frame (its confirm step ran) */
static int s_xp_back;                               /* players 3-4 pressed BACK: leave the select */
static uint32_t s_xp_text_a3, s_xp_text_args[4];  /* a menu text's drawer arguments */
static int s_xp_text_ok;

/* Players 1-2's prompt on the select (0x80034E0C, per player: the number in
 * the middle, the name under it, BACK over it and the pad glyphs around it,
 * each part one call of the text drawer at an offset from the middle):
 * player 1's, the first drawn in a frame, kept part by part (string, colour,
 * offset) and drawn again for players 3-4 with their number and name. */
typedef struct { uint32_t ra, a0, a3, st[4]; int16_t dx, dy; } XpPart;
static uint32_t s_xp_prompt_frame = 0xFFFFFFFFu;
static int s_xp_prompt_x, s_xp_prompt_y, s_xp_prompt_first;
static int s_xp_prompt2_x, s_xp_prompt2_y;           /* player 2's prompt's middle */
/* A prompt swells when its player moves: size s1 = base + base * max(0, 25 -
 * counter) / 100 (0x80035088), the counter (0x800A9B98 + 4 * player) set to
 * 0 by a move and advanced by the frame step 0x800A9B94. The size sets the
 * parts' offsets from the middle and their last two drawer arguments
 * (s1 * 5 / 16 and s1 / 2). Players 3-4's counters: XP_ANIM. */
#define XP_SWELL      0x800A9B98u
#define XP_SWELL_STEP 0x800A9B94u
#define XP_SWELL_END  25
#define XP_ANIM       0x800AA0CCu   /* halfword per player 3-4: their prompt's counter */
#define XP_CANCEL_TEXT 0x8009D5D0u  /* the prompt's CANCEL, a pointer per language */
static uint32_t s_xp_prompt2_frame = 0xFFFFFFFFu;

/* Two kept prompts: a player choosing (0) and one who confirmed (1: the
 * game then draws CANCEL over it, the Cross glyph under it and no name).
 * Each is taken from player 1's or player 2's prompt in that state, at rest
 * (game.toml "charsel-back-*": a choosing prompt always shows BACK)
 * (just after a move it swells: its size from the counter 0x800A9B98, and
 * players 3-4 have their own). */
static XpPart s_xp_tmpl[2][8];
static int s_xp_tmpl_n[2], s_xp_tmpl_base[2];
static int s_xp_cap_state = -1, s_xp_cap_x, s_xp_cap_y;

static void xp_prompt_note(struct CPUState* cpu, uint32_t ra) {
    if (s_xp_flips - s_xp_charsel_seen >= 4u) return;   /* the character select only */
    const int x = (int)(int16_t)cpu->gpr[5], y = (int)(int16_t)cpu->gpr[6];
    if (ra == RA_NUMBER) {
        s_xp_prompt_first = s_xp_prompt_frame != s_xp_flips;   /* player 1's: the frame's first */
        s_xp_prompt_frame = s_xp_flips;
        const uint32_t pl = s_xp_prompt_first ? 0u : 1u;
        if (pl == 0u) { s_xp_prompt_x = x; s_xp_prompt_y = y; }
        else { s_xp_prompt2_x = x; s_xp_prompt2_y = y; s_xp_prompt2_frame = s_xp_flips; }
        s_xp_cap_state = -1;
        if ((int32_t)psx_mod_read_word(XP_SWELL + 4u * pl) < XP_SWELL_END) return;
        const int st = psx_mod_read_byte(XP_P_READY + pl) != 0;
        s_xp_cap_state = st;
        s_xp_tmpl_n[st] = 0;
        s_xp_tmpl_base[st] = (int)(int16_t)psx_mod_read_half(0x800A9594u)   /* gp+1860 */;
        s_xp_cap_x = x; s_xp_cap_y = y;
    } else if (s_xp_prompt_frame != s_xp_flips || s_xp_cap_state < 0) {
        return;
    }
    const int st = s_xp_cap_state;
    if (s_xp_tmpl_n[st] >= 8) return;
    XpPart* p = &s_xp_tmpl[st][s_xp_tmpl_n[st]++];
    p->ra = ra; p->a0 = cpu->gpr[4]; p->a3 = cpu->gpr[7];
    for (int i = 0; i < 4; i++) p->st[i] = psx_mod_read_word(cpu->gpr[29] + 16u + 4u * (uint32_t)i);
    p->dx = (int16_t)(x - s_xp_cap_x); p->dy = (int16_t)(y - s_xp_cap_y);
}

/* The select's characters stand along the window sill, one spot per cursor
 * place (0x800A592C: cursor place -> character), left to right; the one-player
 * select's camera targets them from the level's table (0x800CCEF8 -> per place: the
 * target x,y,z, then the camera's x,y,z, int32). A character not picked
 * stands at its spot: players 3-4's prompts are drawn over it, projected
 * with the frame's camera (kept at the scenery draw 0x80043538: the view's
 * matrix copy at +96, its first row carrying the widescreen X scale like
 * the prompts' frame, the camera at +80, the GTE's projection). Only unlocked characters stand
 * there (0x800D83F4 + 8 * character). */
#define XP_CURSOR_CHARS 0x800A592Cu
#define XP_SPOTS_PTR    0x800CCEF8u   /* -> the level's camera spots: a count word, then the spots */
#define XP_UNLOCKED     0x800D83F4u
#define XP_SCENE_DRAW   0x80043538u
#define XP_VIEW         0x1F800374u
static float s_xp_cam_m[9], s_xp_cam_p[3], s_xp_cam_h, s_xp_cam_ofx, s_xp_cam_ofy;
static uint32_t s_xp_cam_frame = 0x80000000u;

static void xp_scene_draw_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (s_xp_flips - s_xp_charsel_seen >= 4u) return;
    float m[9];
    for (int i = 0; i < 9; i++) m[i] = (float)(int16_t)psx_mod_read_half(XP_VIEW + 96u + 2u * (uint32_t)i) / 4096.0f;
    const float r0 = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
    const float r1 = sqrtf(m[3] * m[3] + m[4] * m[4] + m[5] * m[5]);
    const float h = (float)(cpu->gte_ctrl[26] & 0xFFFFu);
    if (r0 <= 0.0f || r1 <= 0.0f || h <= 0.0f) return;
    /* (the first row keeps its widescreen scale: the prompts are placed in
     * the same widened frame as the scenery) */
    memcpy(s_xp_cam_m, m, sizeof m);
    for (int i = 0; i < 3; i++)
        s_xp_cam_p[i] = (float)(int32_t)psx_mod_read_word(XP_VIEW + 80u + 4u * (uint32_t)i);
    s_xp_cam_h = h;
    s_xp_cam_ofx = (float)(int32_t)cpu->gte_ctrl[24] / 65536.0f;
    s_xp_cam_ofy = (float)(int32_t)cpu->gte_ctrl[25] / 65536.0f;
    s_xp_cam_frame = s_xp_flips;
}

static int xp_char_place(int c) {   /* the character's cursor place, -1 none */
    for (int i = 0; i < XP_NCHARS; ++i)
        if ((int)psx_mod_read_byte(XP_CURSOR_CHARS + (uint32_t)i) == c) return i;
    return -1;
}

static int xp_char_unlocked(int c) {
    return c >= 0 && c < XP_NCHARS && c != XP_CHAR_SKIP && psx_mod_read_byte(XP_UNLOCKED + 8u * (uint32_t)c) != 0;
}

/* Where the prompt of a player standing over character c goes (the prompt's
 * middle, in the select's frame): player 3 over the head (like player 1's,
 * at the top), player 4 under the feet (like player 2's, at the bottom), a
 * little aside when that player is on the same character. 0 if it cannot be
 * placed. */
#define XP_FLOOR_Y   (-1200.0f)   /* the sill's floor (world y) */
static int xp_project(const float w[3], float* sx, float* sy) {
    float p[3];
    for (int i = 0; i < 3; i++) p[i] = w[i] - s_xp_cam_p[i];
    const float* m = s_xp_cam_m;
    const float vx = m[0] * p[0] + m[1] * p[1] + m[2] * p[2];
    const float vy = m[3] * p[0] + m[4] * p[1] + m[5] * p[2];
    const float vz = m[6] * p[0] + m[7] * p[1] + m[8] * p[2];
    if (vz < 16.0f) return 0;
    *sx = s_xp_cam_ofx + s_xp_cam_h * vx / vz;
    *sy = s_xp_cam_ofy + s_xp_cam_h * vy / vz;
    return 1;
}

static int xp_char_screen(int c, int i, int* x, int* y) {
    if (s_xp_flips - s_xp_cam_frame >= 4u) return 0;
    const int place = xp_char_place(c);
    if (place < 0) return 0;
    float w[3], sx, sy;
    const uint32_t spots = psx_mod_read_word(XP_SPOTS_PTR) + 4u;
    if (spots < 0x80000004u || spots >= 0x80200000u) return 0;
    for (int k = 0; k < 3; k++)
        w[k] = (float)(int32_t)psx_mod_read_word(spots + 24u * (uint32_t)place + 4u * (uint32_t)k);
    if (i == 0) {
        if (!xp_project(w, &sx, &sy)) return 0;
        sy -= (float)XP_PROMPT_RISE;   /* over the head */
    } else {
        w[1] = XP_FLOOR_Y;
        if (!xp_project(w, &sx, &sy)) return 0;
        sy += (float)XP_PROMPT_DROP;   /* under the feet */
    }
    /* player 1 (2) on the same character: its prompt is there already;
     * player 3's goes just under player 1's, player 4's just over player 2's */
    if ((int)(int8_t)psx_mod_read_byte(XP_P_CHARS + (uint32_t)i) == c) {
        if (i == 0 && s_xp_prompt_frame - s_xp_flips + 1u <= 1u) { sx = (float)s_xp_prompt_x; sy = (float)(s_xp_prompt_y + XP_PROMPT_STACK); }
        if (i == 1 && s_xp_prompt2_frame - s_xp_flips + 1u <= 1u) { sx = (float)s_xp_prompt2_x; sy = (float)(s_xp_prompt2_y - XP_PROMPT_STACK); }
    }
    *x = (int)lrintf(sx);
    *y = (int)lrintf(sy);
    return 1;
}

static int xp_char_taken(int c, int i) {   /* by players 1-2 or the other extra player */
    if (c == (int)psx_mod_read_byte(XP_P_CHARS) || c == (int)psx_mod_read_byte(XP_P_CHARS + 1u)) return 1;
    for (int j = 0; j < xp_players(); ++j)
        if (j != i && psx_mod_read_byte(XP_PICK + (uint32_t)j) == (uint8_t)(c + 1)) return 1;
    return 0;
}

/* Another player confirmed character c (players 1-2: the game's flags and
 * characters; players 3-4: ours). me: 0-1 players 1-2, 2-3 players 3-4. */
static int xp_char_confirmed(int c, int me) {
    if (c < 0) return 0;
    for (int p = 0; p < 2; ++p)
        if (p != me && psx_mod_read_byte(XP_P_READY + (uint32_t)p) &&
            (int)(int8_t)psx_mod_read_byte(XP_P_CHARS + (uint32_t)p) == c) return 1;
    for (int j = 0; j < xp_players(); ++j)
        if (j + 2 != me && psx_mod_read_byte(XP_READY + (uint32_t)j) &&
            (int)psx_mod_read_byte(XP_PICK + (uint32_t)j) - 1 == c) return 1;
    return 0;
}

/* Players 1-2 confirming: also refused on a character players 3-4 confirmed. */
static void xp_can_pick_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (!s_xp_online || cpu->pc != 0) return;
    const int p = (int)(int16_t)cpu->gpr[4];
    if (p < 0 || p > 1) return;
    const int c = (int)(int8_t)psx_mod_read_byte(XP_P_CHARS + (uint32_t)p);
    for (int j = 0; j < xp_players(); ++j)
        if (psx_mod_read_byte(XP_READY + (uint32_t)j) && (int)psx_mod_read_byte(XP_PICK + (uint32_t)j) - 1 == c) {
            cpu->gpr[2] = 0;
            psx_mod_finish_function();
            return;
        }
}

/* The select's camera (0x8006B248(camera out, target out, players)): with two
 * players it looked between their two characters' spots, so it panned
 * along the sill as they moved and the characters near the screen's edges
 * were stretched by the wide view. It now always looks between the sill's
 * two ends (the view the game gives with the two players there): the whole
 * sill, still. Table: the level's camera spots (0x800CCEF8 -> count word,
 * then per place a target x,y,z and a camera x,y,z, int32). */
#define XP_SEL_CAMERA  0x8006B248u
static void xp_sel_camera_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0 || (int16_t)cpu->gpr[6] != 2) return;
    const uint32_t tbl = psx_mod_read_word(XP_SPOTS_PTR);
    if (tbl < 0x80000000u || tbl >= 0x80200000u) return;
    const uint32_t cam = cpu->gpr[4], tgt = cpu->gpr[5];
    const uint32_t a = tbl + 4u, b = tbl + 4u + 24u * (uint32_t)(XP_NCHARS - 1);
    int32_t t[3], cz;
    for (uint32_t k = 0; k < 3u; ++k)
        t[k] = (int32_t)((((int32_t)psx_mod_read_word(a + 4u * k)) << 5) + (((int32_t)psx_mod_read_word(b + 4u * k)) << 5)) >> 1;
    cz = (int32_t)((((int32_t)psx_mod_read_word(a + 20u)) << 5) + (((int32_t)psx_mod_read_word(b + 20u)) << 5)) >> 1;
    for (uint32_t k = 0; k < 3u; ++k) psx_mod_write_word(tgt + 4u * k, (uint32_t)t[k]);
    psx_mod_write_word(cam + 0u, (uint32_t)t[0]);
    psx_mod_write_word(cam + 4u, (uint32_t)t[1]);
    psx_mod_write_word(cam + 8u, (uint32_t)(cz - 8192));
    psx_mod_finish_function();
}

/* The race waits for players 3-4. The players' confirm step
 * (0x8006F9BC, each frame on the select) started the race when players 1-2's
 * confirmations reached the player count (0x800A9794); game.toml patch
 * "charsel-confirm-*" adds this byte to that count: 1 while players 3-4 are
 * still choosing, so the game's own last confirmation doesn't start it, and
 * when players 3-4 confirm last, the race starts here the way the game
 * does it (the count cleared, the step returning 1). Without this plugin the
 * byte stays 0: the game as it was. */
#define XP_SEL_CONFIRM 0x8006F9BCu
#define XP_SEL_COUNT   0x800A9794u   /* byte: players choosing on the select */
#define XP_SEL_WAIT    0x800AA0C1u   /* byte: players 3-4 still choosing (game RAM it never uses) */
#define XP_SEL_DONE    0x800A9F12u   /* gp+0x10C2: confirmations (byte) */
static void xp_sel_confirm_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    s_xp_charsel_seen = s_xp_flips;   /* the select (the menus' house has other screens) */
    if (s_xp_back) {
        /* players 3-4's BACK, as players 1-2's Triangle (0x80071044): the
         * menu state 0x800A9EF2 = 1 and its two timers 50, the back sound
         * (s3 = 40) - inside the select's step, which sees the state change
         * and moves the camera at its pace */
        s_xp_back = 0;
        psx_mod_write_half(0x800A9EF2u, 1);
        psx_mod_write_word(0x800A97B0u, 50);
        psx_mod_write_word(0x800A97ACu, 50);
        cpu->gpr[19] = 40;
        cpu->gpr[2] = 0;
        psx_mod_finish_function();
        return;
    }
    int wait = 0;
    if (s_xp_online)
        for (int j = 0; j < xp_players(); ++j)
            if (!psx_mod_read_byte(XP_READY + (uint32_t)j)) wait = 1;
    if (psx_mod_read_byte(XP_SEL_WAIT) != (uint8_t)wait) psx_mod_write_byte(XP_SEL_WAIT, (uint8_t)wait);
    if (wait || !s_xp_online || xp_players() <= 0) return;
    const int n = (int)(int8_t)psx_mod_read_byte(XP_SEL_COUNT);
    if (n <= 0 || n > 2) return;
    for (int p = 0; p < n; ++p)
        if (!psx_mod_read_byte(XP_P_READY + (uint32_t)p)) return;
    /* everyone confirmed, players 3-4 last: the step's own start */
    psx_mod_write_half(0x800A9BA0u, 0xFFFFu);
    psx_mod_write_half(0x800A9F6Cu, 0xFFFFu);
    psx_mod_write_byte(XP_SEL_DONE, (uint8_t)n);
    psx_mod_write_byte(XP_SEL_COUNT, 0);
    cpu->gpr[2] = 1;
    psx_mod_finish_function();
}

/* The select starting: players 3-4's confirmations cleared with the game's. */
#define XP_SEL_FROM_1P 0x80070DC8u   /* return of the main menu's "1 PLAYER" select start */
#define XP_SEL_FROM_2P 0x80070E6Cu   /* return of its "2 PLAYERS" one */
static void xp_sel_init_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    for (uint32_t j = 0; j < 2u; ++j) {
        psx_mod_write_byte(XP_READY + j, 0);
        psx_mod_write_half(XP_ANIM + 2u * j, 0);   /* their prompts swell as they first show, as players 1-2's */
    }
    /* the two-player select (a0 = 2) with 3-4 players chosen on the main
     * menu: they join it, on this PC; the one-player select or 2 chosen:
     * not (an online session sets its own players) */
    if (s_xp_fake4 || s_state != ST_OFF) return;
    /* only from the main menu's choice (1 or 2 players): the select is also
     * started again on the way into the race (0x80081BCC, 0x80084C8C), which
     * ended the session there and gave karts 3-4 random characters */
    const uint32_t ra = cpu->gpr[31];
    say("players 3-4: select starts (from %08X, a0 %d, local %d)", ra, (int)(int16_t)cpu->gpr[4], s_local_n);
    if (ra != XP_SEL_FROM_1P && ra != XP_SEL_FROM_2P) return;
    const int want = ra == XP_SEL_FROM_2P ? s_local_n : 2;
    if (want > 2) { xp_session(want, 0); s_xp_local = 1; }
    else if (s_xp_local) { xp_session(0, 0); }
}

/* The characters under the cursors are lit (light, pose, smile): each frame
 * the select's step 0x800740A8 goes through the 12 characters, lit = player
 * 1's or player 2's. game.toml "charsel-lit-*": lit = player 1's, or a bit of
 * this halfword (game RAM it never uses), kept here at the step's start:
 * player 1's and 2's (as the game had them) and players 3-4's. The light on
 * them (0x8007E5A0: the model parts' colour 0x1000) takes the same halfword,
 * "charsel-light-*", in place of its loop over players 1-2's cursors. */
#define XP_SEL_STEP   0x800740A8u
#define XP_LIT_MASK   0x800AA0C2u
#define XP_P1_PLACE   0x800C2E70u   /* player 1's cursor place */
#define XP_P2_PLACE   0x800C2EA4u   /* player 2's cursor place (player 1's + 52) */
static void xp_sel_step_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    const int n = (int)(int8_t)psx_mod_read_byte(XP_SEL_COUNT);
    uint16_t mask = 0;
    {   /* player 1's: the light's loop ("charsel-light-*") takes them all from here */
        const int c = (int)psx_mod_read_byte(XP_CURSOR_CHARS + (uint32_t)(int8_t)psx_mod_read_byte(XP_P1_PLACE));
        if (c >= 0 && c < XP_NCHARS) mask |= (uint16_t)(1u << c);
    }
    if (n >= 2) {
        const int c = (int)psx_mod_read_byte(XP_CURSOR_CHARS + (uint32_t)(int8_t)psx_mod_read_byte(XP_P2_PLACE));
        if (c >= 0 && c < XP_NCHARS) mask |= (uint16_t)(1u << c);
    }
    if (n > 0 && s_xp_online && s_xp_flips - s_xp_charsel_seen < 4u)
        for (int j = 0; j < xp_players(); ++j) {
            const int c = (int)psx_mod_read_byte(XP_PICK + (uint32_t)j) - 1;
            if (c >= 0 && c < XP_NCHARS) mask |= (uint16_t)(1u << c);
        }
    if (psx_mod_read_half(XP_LIT_MASK) != mask) psx_mod_write_half(XP_LIT_MASK, mask);
}

static void xp_charsel_hook(struct CPUState* cpu, uint32_t address) {
    (void)cpu; (void)address;
    /* the front end (level 18-19: the menus' house), not a race (it runs there too) */
    if (psx_mod_read_word(0x800AA00Cu) - 18u >= 2u) return;
    s_charsel_ui = s_ui_frame;   /* a session may start here */
    if (!s_xp_online) return;
    if (s_xp_flips - s_xp_charsel_seen >= 4u) return;   /* the menus' house, not the select */
    for (int i = 0; i < xp_players(); ++i) {
        const uint16_t b = psx_mod_read_half(XP_PADS + 2u * (uint32_t)i);
        const uint16_t prev = psx_mod_read_half(XP_PREV + 2u * (uint32_t)i);
        const uint16_t press = (uint16_t)(b & ~prev);
        if (b != prev) psx_mod_write_half(XP_PREV + 2u * (uint32_t)i, b);
        int pick = (int)psx_mod_read_byte(XP_PICK + (uint32_t)i) - 1;
        int ready = psx_mod_read_byte(XP_READY + (uint32_t)i) != 0;
        /* like players 1-2: the cursor goes over every unlocked character
         * (none skipped, wherever the others are); Cross confirms it unless
         * another player confirmed it, Triangle takes the confirmation back */
        if (ready) {
            if (press & BTN_TRIANGLE) ready = 0;
        } else if (press & BTN_TRIANGLE) {
            /* BACK: leaves the select, the way players 1-2's Triangle does */
            s_xp_back = 1;   /* done in the confirm step (xp_sel_confirm_hook) */
        } else {
            int dir = (press & 0x0020u) ? 1 : (press & 0x0080u) ? -1 : 0;   /* Right / Left */
            const int stale = pick < 0 || !xp_char_unlocked(pick);
            if (dir || stale) {
                int at = pick >= 0 ? xp_char_place(pick) : -1;
                if (at < 0) at = dir < 0 ? XP_NCHARS : -1;
                if (!dir) dir = 1;
                for (int n = 0; n < XP_NCHARS; ++n) {
                    at = (at + dir + XP_NCHARS) % XP_NCHARS;
                    const int c = (int)psx_mod_read_byte(XP_CURSOR_CHARS + (uint32_t)at);
                    if (xp_char_unlocked(c)) { pick = c; break; }
                }
            }
            if ((press & BTN_CROSS) && pick >= 0 && !xp_char_confirmed(pick, i + 2)) ready = 1;
        }
        if (cpu->gpr[4] == 0u) {   /* once a frame (the hook runs per player) */
            const int moved = pick + 1 != (int)psx_mod_read_byte(XP_PICK + (uint32_t)i) ||
                              ready != (int)psx_mod_read_byte(XP_READY + (uint32_t)i);   /* a move or a (un)confirm */
            int a = (int)psx_mod_read_half(XP_ANIM + 2u * (uint32_t)i);
            a = moved ? 0 : a + (int)psx_mod_read_word(XP_SWELL_STEP);
            /* not shown yet (its prompt is copied from players 1-2's at rest,
             * the select's first time): it swells once it shows */
            if (s_xp_tmpl_n[0] == 0 && s_xp_tmpl_n[1] == 0) a = 0;
            if (a > XP_SWELL_END) a = XP_SWELL_END;
            if (a < 0) a = 0;
            if ((uint16_t)a != psx_mod_read_half(XP_ANIM + 2u * (uint32_t)i))
                psx_mod_write_half(XP_ANIM + 2u * (uint32_t)i, (uint16_t)a);
        }
        {   /* the select's sounds, as players 1-2's (0x8006E63C / 0x8006F9BC:
             * 0x80063D10(sound, 5120, volume, volume)): a move (25), a confirm
             * (33), a confirm taken back (40), a refused confirm (2) */
            const int was_pick = (int)psx_mod_read_byte(XP_PICK + (uint32_t)i) - 1;
            const int was_ready = psx_mod_read_byte(XP_READY + (uint32_t)i) != 0;
            int snd = -1, vol = 96;
            if (ready && !was_ready) { snd = 33; vol = 160; }
            else if (!ready && was_ready) snd = 40;
            else if (!ready && (press & BTN_CROSS) && pick >= 0) snd = 2;
            else if (pick != was_pick && was_pick >= 0) { snd = 25; vol = 64; }
            if (snd >= 0) {
                uint32_t keep[32]; memcpy(keep, cpu->gpr, sizeof keep);
                const uint32_t pc = cpu->pc;
                (void)xp_guest_call(cpu, XP_ONCE_FN, cpu->gpr[31], (uint32_t)snd, 5120u, (uint32_t)vol, (uint32_t)vol);
                memcpy(cpu->gpr, keep, sizeof keep); cpu->pc = pc;
            }
        }
        if ((uint8_t)ready != psx_mod_read_byte(XP_READY + (uint32_t)i))
            psx_mod_write_byte(XP_READY + (uint32_t)i, (uint8_t)ready);
        if ((uint8_t)(pick + 1) != psx_mod_read_byte(XP_PICK + (uint32_t)i))
            psx_mod_write_byte(XP_PICK + (uint32_t)i, (uint8_t)(pick + 1));
    }
}

/* Each kart's character is its init's argument (0x800667E8(kart, character,
 * grid position, flags); the race's setup 0x8008329C draws the game's own
 * karts' at random right there, and the init loads the model): karts 3-4
 * (the kart slots players 3-4 drive, 0x800C1478 + 812 * 2..3) get their
 * players' picks; a kart of the game's own that drew a picked character
 * gets a free one instead. The third argument is the kart's place on the
 * grid, not its slot: some races shuffle the grid (player 1 starting
 * fourth...), and the picks went to the karts starting third and fourth. */
static uint8_t s_init_char[8];        /* the characters this race's setup gave each slot */
static uint32_t s_init_flip[8];
static void xp_kart_init_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->pc != 0) return;
    const uint32_t kart = cpu->gpr[4];
    if (kart < XP_KARTS || (kart - XP_KARTS) % XP_KART_STRIDE || (kart - XP_KARTS) / XP_KART_STRIDE >= 8u) return;
    const uint32_t slot = (kart - XP_KARTS) / XP_KART_STRIDE;
    const int was = (int)(int8_t)cpu->gpr[5];
    int c = was;
    if (s_xp_online && slot >= 2u && slot <= 3u) {
        const int i = (int)slot - 2;
        if (i < xp_players()) {   /* a player's kart: the pick, if still free */
            const int pick = (int)psx_mod_read_byte(XP_PICK + (uint32_t)i) - 1;
            if (pick >= 0 && pick < XP_NCHARS && !xp_char_taken(pick, i)) c = pick;
        } else {                  /* the game's own: not a character a player picked */
            int clash = 0;
            for (int j = 0; j < xp_players(); ++j)
                if ((int)psx_mod_read_byte(XP_PICK + (uint32_t)j) - 1 == c) clash = 1;
            if (clash)
                for (int n = 0; n < XP_NCHARS; ++n) {
                    int used = n == XP_CHAR_SKIP || xp_char_taken(n, -1);
                    for (uint32_t q = 0; q < 8u && !used; ++q)   /* the karts set up so far */
                        used = q != slot && s_xp_flips - s_init_flip[q] < 4u && s_init_char[q] == (uint8_t)n;
                    if (!used) { c = n; break; }
                }
        }
        if (!psx_modrb_resimulating())
            say("players 3-4: kart %u (grid %d) gets character %d (the game drew %d)", slot + 1u,
                (int)(int16_t)cpu->gpr[6], c, was);
        cpu->gpr[5] = (uint32_t)c;
    }
    s_init_char[slot] = (uint8_t)c;
    s_init_flip[slot] = s_xp_flips;
}

/* the drawer's arguments of a menu text (font, colour...), for our lines */
void xp_text_args_take(struct CPUState* cpu) {
    s_xp_text_a3 = cpu->gpr[7];
    for (int i = 0; i < 4; i++) s_xp_text_args[i] = psx_mod_read_word(cpu->gpr[29] + 16u + 4u * (uint32_t)i);
    s_xp_text_ok = 1;
}

static void xp_text(struct CPUState* cpu, const char* s, int x, int y) {
    const uint32_t str = guest_text(s);
    const uint32_t sp = cpu->gpr[29];
    for (int i = 0; i < 4; i++) psx_mod_write_word(sp + 16u + 4u * (uint32_t)i, s_xp_text_args[i]);
    cpu->gpr[7] = s_xp_text_a3;
    xp_call(cpu, TEXT_FN, str, (uint32_t)x, (uint32_t)y);
}

static void xp_char_name(int c, char* out, size_t cap) {
    out[0] = 0;
    if (c < 0 || c >= XP_NCHARS) return;
    const uint32_t p = psx_mod_read_word(XP_NAMES + 24u * (uint32_t)c + 4u * (uint32_t)ui_lang());
    size_t n = 0;
    for (; n + 1 < cap; ++n) {
        const uint8_t ch = psx_mod_read_byte(p + (uint32_t)n);
        if (!ch) break;
        out[n] = (char)ch;
    }
    out[n] = 0;
}

/* In the sandbox: players 3-4's picks, drawn over the select's frame. */
static int xp_charsel_pass(struct CPUState* cpu, void* user) {
    (void)user;
    static const char* const label[6] = { "PLAYER", "JOUEUR", "SPIELER", "GIOCATORE", "JUGADOR", "SPELER" };
    static const char* const random_[6] = { "RANDOM", "AU HASARD", "ZUFALL", "CASUALE", "AL AZAR", "WILLEKEURIG" };
    cpu->gpr[29] -= 0x400u;
    const uint32_t buf = psx_mod_read_word(XP_BUF);
    xp_call(cpu, XP_CLEAR_OT_FN, buf + 0x2B4u, 0x824u, 0);
    psx_mod_write_word(XP_PRIM_PTR, buf + 0x2504u);
    psx_mod_write_word(0x800A9DF8u, buf + 0x118C4u);
    xp_call(cpu, XP_FULL_ENV_FN, 0, 0, 0);
    for (int i = 0; i < xp_players(); ++i) {
        char name[40], line[64];
        const int pick = (int)psx_mod_read_byte(XP_PICK + (uint32_t)i) - 1;
        if (pick >= 0) xp_char_name(pick, name, sizeof name);
        else snprintf(name, sizeof name, "%s", random_[ui_lang()]);
        const int ready = psx_mod_read_byte(XP_READY + (uint32_t)i) != 0;
        int ts = ready;
        if (s_xp_tmpl_n[ts] == 0) ts = !ts;
        /* confirmed, before players 1-2 showed that prompt: the choosing one
         * made into it (CANCEL over it, the game's table 0x8009D5D0 per
         * language, and no name) */
        XpPart made[8];
        const XpPart* tp = s_xp_tmpl[ts];
        int tn = s_xp_tmpl_n[ts];
        if (ready && ts == 0) {
            int m = 0;
            for (int k = 0; k < tn; ++k) {
                if (tp[k].ra == RA_LBL_BOTTOM) continue;
                made[m] = tp[k];
                if (made[m].ra == RA_LBL_TOP) made[m].a0 = psx_mod_read_word(XP_CANCEL_TEXT + 4u * (uint32_t)ui_lang());
                ++m;
            }
            tp = made; tn = m;
        }
        if (tn > 0 && tp[0].ra == RA_NUMBER) {
            /* players 1-2's prompt, at a free place of the window: player 3
             * top right (player 1 is top left), player 4 bottom left of the
             * middle (player 2 is bottom right) */
            /* over the picked character's spot on the sill (else a free place) */
            static const int16_t at0[2][2] = { { 321, 70 }, { 230, 76 } };
            int at[2][2] = { { at0[0][0], at0[0][1] }, { at0[1][0], at0[1][1] } };
            (void)xp_char_screen(pick, i, &at[i][0], &at[i][1]);
            char num[4];
            snprintf(num, sizeof num, "%d", 3 + i);
            const int base = s_xp_tmpl_base[ts];
            int swell = XP_SWELL_END - (int)psx_mod_read_half(XP_ANIM + 2u * (uint32_t)i);
            if (swell < 0) swell = 0;
            const int s1 = base + base * swell / 100;
            for (int k = 0; k < tn; ++k) {
                XpPart q = tp[k];
                const XpPart* p = &q;
                if (base > 0 && s1 != base) {   /* swollen: offsets and size scaled */
                    q.dx = (int16_t)(q.dx * s1 / base);
                    q.dy = (int16_t)(q.dy * s1 / base);
                    if ((int32_t)q.st[3] == base / 2) {
                        q.st[3] = (uint32_t)(s1 / 2);
                        q.st[2] = (uint32_t)((int32_t)q.st[2] * s1 / base);
                    }
                }
                const uint32_t str = p->ra == RA_NUMBER ? guest_text(num)
                                   : p->ra == RA_LBL_BOTTOM ? guest_text(name) : p->a0;
                const uint32_t sp = cpu->gpr[29];
                for (int w = 0; w < 4; w++) psx_mod_write_word(sp + 16u + 4u * (uint32_t)w, p->st[w]);
                cpu->gpr[7] = p->a3;
                { extern uint32_t g_tsr_ui_ra_override; g_tsr_ui_ra_override = p->ra; }   /* placed like the game's */
                xp_call(cpu, TEXT_FN, str, (uint32_t)(at[i][0] + p->dx), (uint32_t)(at[i][1] + p->dy));
            }
            continue;
        }
        (void)line; (void)label;   /* no prompt seen yet (it shows after the select's first frames) */
    }
    s_xp_drawing = 1;
    psx_mod_write_word(0x1F801814u, 0x04000002u);           /* GP1(04): DMA CPU -> GP0 */
    psx_mod_write_word(0x1F8010A0u, (buf + 0x2340u) & 0xFFFFFFu);
    psx_mod_write_word(0x1F8010A4u, 0);
    psx_mod_write_word(0x1F8010A8u, 0x01000401u);           /* linked list, start */
    s_xp_drawing = 0;
    return 1;
}

/* ---- players 3 and 4: what they hear ---------------------------------------
 *
 * The sound chip is part of the game: every PC must play the same sounds.
 * So players 3-4 get what the split screen gives players 1-2: a sound's
 * volume is set by the nearest player. The game's positional sound
 * 0x80073BC0(sound, a1, scale, x, [y, z, key]) takes the nearest of the two
 * cameras (volume 8192 - 32 * sqrt(d), d the squared distance / 1024 per
 * axis, nothing past d 0xFFFF), then a looped sound (0x80063FAC, keyed: eight
 * slots, each dropped when not refreshed) or a one-shot (0x80063D10). With
 * players 3-4 it is done here the same way, karts 3-4 counting as listeners
 * too. Their engine sound (game.toml humans-80067460: the players' engine
 * code now runs for them) and their other looped kart sounds get keys of
 * their own (the game keys them by kart index + 0/2/4, which would clash);
 * their held-item hum is left out (slots). The characters' voices: below.
 * A few other sound kinds keep their own listener loops: the two cameras. */
#define XP_SOUND_FN   0x80073BC0u
#define XP_SQRT_FN    0x80088C98u
#define XP_LOOP_FN    0x80063FACu
#define XP_CAM_POS    0x800C2F64u   /* camera + 0x44: x, y, z */

static uint32_t xp_guest_call(struct CPUState* cpu, uint32_t fn, uint32_t ra,
                              uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    cpu->gpr[4] = a0; cpu->gpr[5] = a1; cpu->gpr[6] = a2; cpu->gpr[7] = a3;
    cpu->gpr[31] = ra;
    cpu->pc = 0;
    psx_dispatch_call(cpu, fn, ra);
    return cpu->gpr[2];
}

static void xp_sound_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (!s_xp_online || cpu->pc != 0 || !psx_mod_read_byte(SPLIT_SCREEN)) return;
    const int extra = xp_players();
    if (extra <= 0) return;
    const uint32_t sp = cpu->gpr[29], ra = cpu->gpr[31];
    const int32_t x = (int32_t)cpu->gpr[7];
    const int32_t y = (int32_t)psx_mod_read_word(sp + 16u), z = (int32_t)psx_mod_read_word(sp + 20u);
    const int16_t sound = (int16_t)cpu->gpr[4], a1 = (int16_t)cpu->gpr[5], scale = (int16_t)cpu->gpr[6];
    int key = (int16_t)psx_mod_read_word(sp + 24u);
    {   /* karts 3-4's looped kart sounds: keys of their own */
        int k = -1, base = 0;
        if (ra == 0x80067538u) { k = key; base = 0x7F10; }            /* engine: key = kart */
        else if (ra == 0x800675D8u) { k = key - 2; base = 0x7F20; }   /* key = kart + 2 */
        else if (ra == 0x80068980u) { k = key - 4; base = 0x7F30; }   /* key = kart + 4 */
        if (k >= 2 && k < 4) key = base + k;
        /* the eight looped slots (0x800D7EE8, 24 bytes: key word, voice
         * halfword +0x12, -1 free): four engines and players 1-2's held-item
         * sound already take six. Karts 3-4's held-item sound takes a slot
         * only while another one stays free, and lets it go (not refreshed,
         * the game drops it) once none is, so the other looped sounds still
         * find one (game RAM: the same choice on every PC) */
        if (base == 0x7F20 && k >= 2 && k < 4) {
            int mine = 0, free = 0;
            for (uint32_t i = 0; i < 8u; ++i) {
                const uint32_t slot = 0x800D7EE8u + 24u * i;
                if ((int32_t)psx_mod_read_word(slot) == key) mine = 1;
                else if ((int16_t)psx_mod_read_half(slot + 0x12u) == -1) free++;
            }
            if (free < (mine ? 1 : 2)) { psx_mod_finish_function(); return; }
        }
    }
    /* the nearest listener: the players' cameras, then karts 3-4 */
    int32_t best = 0x7FFFFFFF;
    const int cams = (int)(int8_t)psx_mod_read_byte(0x800A97E4u);
    for (int i = 0; i < cams + extra; ++i) {
        uint32_t p;
        if (i < cams) p = XP_CAM_POS + 0x88u * (uint32_t)i;
        else p = XP_KARTS + (uint32_t)(2 + i - cams) * XP_KART_STRIDE + 32u;
        const int32_t dx = (int32_t)(x - (int32_t)psx_mod_read_word(p)) >> 10;
        const int32_t dy = (int32_t)(y - (int32_t)psx_mod_read_word(p + 4u)) >> 10;
        const int32_t dz = (int32_t)(z - (int32_t)psx_mod_read_word(p + 8u)) >> 10;
        const int32_t d = (int32_t)((uint32_t)(dx * dx) + (uint32_t)(dy * dy) + (uint32_t)(dz * dz));
        if (!(0xFFFF < d) && d < best) best = d;
    }
    uint32_t gpr[32];
    memcpy(gpr, cpu->gpr, sizeof gpr);
    const uint32_t hi = cpu->hi, lo = cpu->lo;
    if (best != 0x7FFFFFFF) {
        cpu->gpr[29] = sp - 64u;   /* a frame of ours under the caller's */
        const int32_t root = (int32_t)xp_guest_call(cpu, XP_SQRT_FN, ra, (uint32_t)best, 0, 0, 0);
        if (g_psx_call_bail || cpu->pc != 0) return;   /* the guest went elsewhere: let it */
        const int32_t vol = 8192 - (int32_t)((uint32_t)root << 5);
        if (vol > 0) {
            const int32_t m = (int32_t)scale * vol;
            const int32_t v = (m >= 0 ? m : m + 8191) >> 13;
            if (v > 0) {
                cpu->gpr[29] = sp - 64u;
                if (key != -1) {
                    psx_mod_write_word(sp - 64u + 16u, 0);
                    (void)xp_guest_call(cpu, XP_LOOP_FN, ra, (uint32_t)(int32_t)(int16_t)key, (uint32_t)(int32_t)sound,
                                        (uint32_t)(int32_t)a1, (uint32_t)v);
                } else {
                    (void)xp_guest_call(cpu, XP_ONCE_FN, ra, (uint32_t)(int32_t)sound, (uint32_t)(int32_t)a1, (uint32_t)v, 0);
                }
                if (g_psx_call_bail || cpu->pc != 0) return;
            }
        }
    }
    memcpy(cpu->gpr, gpr, sizeof gpr);
    cpu->hi = hi; cpu->lo = lo;
    psx_mod_finish_function();   /* done: back to the caller */
}

/* The characters' voices (0x80073D78, every kart in turn): the nearest
 * camera to the kart sets the volume (as above, scale 160), then the one-shot
 * 0x80063D10(sound, 5376, volume) -- not called when no camera is within
 * range. With players 3-4, karts 3-4 count as listeners too: a voice played
 * gets the nearer one's volume. (Also playing the voices left out for the
 * cameras, near karts 3-4 only, made the PCs' games part now and then: the
 * sound library's voice bookkeeping 0x800E24C8.. / 0x800D8918 came out
 * differently. Found later: the runtime's idle skip drifting the PCs'
 * clocks, now off in a session, see session_reset.) A voice no camera is
 * near enough for is played here when kart 3 or 4 is: right after the
 * game's choice, at its next call (the random number 0x8007EFFC, returning
 * to 0x8007403C), the cameras' volume is worked out again as the game did
 * and, when it played nothing, the karts' own. */
#define XP_VOICE_PLAY   0x80074034u   /* ra of the voice's one-shot */

/* the squared distance (game units / 1024 per axis) to the nearest listener */
static int32_t xp_nearest(int32_t x, int32_t y, int32_t z, int with_cams) {
    int32_t best = 0x7FFFFFFF;
    const int cams = with_cams ? (int)(int8_t)psx_mod_read_byte(0x800A97E4u) : 0;
    const int extra = xp_players();
    for (int i = 0; i < cams + extra; ++i) {
        uint32_t p;
        if (i < cams) p = XP_CAM_POS + 0x88u * (uint32_t)i;
        else p = XP_KARTS + (uint32_t)(2 + i - cams) * XP_KART_STRIDE + 32u;
        const int32_t dx = (int32_t)(x - (int32_t)psx_mod_read_word(p)) >> 10;
        const int32_t dy = (int32_t)(y - (int32_t)psx_mod_read_word(p + 4u)) >> 10;
        const int32_t dz = (int32_t)(z - (int32_t)psx_mod_read_word(p + 8u)) >> 10;
        const int32_t d = (int32_t)((uint32_t)(dx * dx) + (uint32_t)(dy * dy) + (uint32_t)(dz * dz));
        if (!(0xFFFF < d) && d < best) best = d;
    }
    return best;
}

/* the voice's volume from the nearest listener (karts 3-4 included); 0: none
 * near. Calls the game's square root (registers kept by the caller). */
static int32_t xp_voice_volume(struct CPUState* cpu, uint32_t kart, uint32_t ra) {
    const int32_t best = xp_nearest((int32_t)psx_mod_read_word(kart + 32u), (int32_t)psx_mod_read_word(kart + 36u),
                                    (int32_t)psx_mod_read_word(kart + 40u), 1);
    if (best == 0x7FFFFFFF) return 0;
    const uint32_t sp = cpu->gpr[29];
    cpu->gpr[29] = sp - 64u;
    const int32_t root = (int32_t)xp_guest_call(cpu, XP_SQRT_FN, ra, (uint32_t)best, 0, 0, 0);
    cpu->gpr[29] = sp;
    if (g_psx_call_bail || cpu->pc != 0) return -1;
    const int32_t vol = 8192 - (int32_t)((uint32_t)root << 5);
    if (vol <= 0) return 0;
    return (vol * 160) >> 13;
}

#define XP_RAND_FN      0x8007EFFCu
#define XP_VOICE_AFTER  0x8007403Cu   /* ra of the random number after the voice */

/* the voice's volume from the nearest of the given listeners, as the game
 * works it out (8192 - 32 * sqrt(d), times 160 >> 13); 0: none near, -1:
 * the guest went elsewhere */
static int32_t xp_voice_level(struct CPUState* cpu, int32_t best, uint32_t ra) {
    if (best == 0x7FFFFFFF) return 0;
    const uint32_t sp = cpu->gpr[29];
    cpu->gpr[29] = sp - 64u;
    const int32_t root = (int32_t)xp_guest_call(cpu, XP_SQRT_FN, ra, (uint32_t)best, 0, 0, 0);
    cpu->gpr[29] = sp;
    if (g_psx_call_bail || cpu->pc != 0) return -1;
    const int32_t vol = 8192 - (int32_t)((uint32_t)root << 5);
    if (vol <= 0) return 0;
    return (vol * 160) >> 13;
}

static void xp_voice_extra_hook(struct CPUState* cpu, uint32_t address) {   /* 0x8007EFFC */
    (void)address;
    if (!s_xp_online || cpu->pc != 0 || cpu->gpr[31] != XP_VOICE_AFTER) return;
    if (!psx_mod_read_byte(SPLIT_SCREEN) || xp_players() <= 0) return;
    uint32_t gpr[32];
    memcpy(gpr, cpu->gpr, sizeof gpr);
    const uint32_t hi = cpu->hi, lo = cpu->lo;
    const uint32_t kart = gpr[17] - 698u;   /* s1: the kart + 698 */
    const int32_t x = (int32_t)psx_mod_read_word(kart + 32u), y = (int32_t)psx_mod_read_word(kart + 36u),
                  z = (int32_t)psx_mod_read_word(kart + 40u);
    /* the cameras alone: the game's own choice (a voice was played) */
    int32_t cams = 0x7FFFFFFF;
    const int ncams = (int)(int8_t)psx_mod_read_byte(0x800A97E4u);
    for (int i = 0; i < ncams; ++i) {
        const uint32_t p = XP_CAM_POS + 0x88u * (uint32_t)i;
        const int32_t dx = (int32_t)(x - (int32_t)psx_mod_read_word(p)) >> 10;
        const int32_t dy = (int32_t)(y - (int32_t)psx_mod_read_word(p + 4u)) >> 10;
        const int32_t dz = (int32_t)(z - (int32_t)psx_mod_read_word(p + 8u)) >> 10;
        const int32_t d = (int32_t)((uint32_t)(dx * dx) + (uint32_t)(dy * dy) + (uint32_t)(dz * dz));
        if (!(0xFFFF < d) && d < cams) cams = d;
    }
    int32_t v = xp_voice_level(cpu, cams, gpr[31]);
    { static int s_t = -1; if (s_t < 0) s_t = env_on("TSR_TEST_XPVOICE"); if (s_t && v > 0) v = 0; }   /* test: always */
    if (v == 0) {
        v = xp_voice_level(cpu, xp_nearest(x, y, z, 0), gpr[31]);
        if (v > 0) {
            cpu->gpr[29] = gpr[29] - 64u;
            (void)xp_guest_call(cpu, XP_ONCE_FN, gpr[31], (uint32_t)(int32_t)(int16_t)gpr[16], 5376u,
                                (uint32_t)v, (uint32_t)v);
            if (g_psx_call_bail || cpu->pc != 0) return;
            static unsigned s_logged;
            if (s_logged < 3u && !psx_modrb_resimulating())
                fprintf(stdout, "TSR ONLINE: players 3-4: voice %d near kart 3-4 (volume %d)\n", (int)(int16_t)gpr[16], (int)v), s_logged++;
        }
    }
    if (v < 0) return;   /* the guest went elsewhere */
    memcpy(cpu->gpr, gpr, sizeof gpr);
    cpu->hi = hi; cpu->lo = lo;
}

static void xp_voice_play_hook(struct CPUState* cpu, uint32_t address) {   /* 0x80063D10 */
    (void)address;
    if (!s_xp_online || cpu->pc != 0 || cpu->gpr[31] != XP_VOICE_PLAY) return;
    if (!psx_mod_read_byte(SPLIT_SCREEN) || xp_players() <= 0) return;
    uint32_t gpr[32];
    memcpy(gpr, cpu->gpr, sizeof gpr);
    const uint32_t hi = cpu->hi, lo = cpu->lo;
    const int32_t v = xp_voice_volume(cpu, gpr[17] - 698u, gpr[31]);   /* s1: the kart + 698 */
    if (v < 0) return;   /* the guest went elsewhere */
    memcpy(cpu->gpr, gpr, sizeof gpr);
    cpu->hi = hi; cpu->lo = lo;
    if (v > (int32_t)cpu->gpr[6]) { cpu->gpr[6] = (uint32_t)v; cpu->gpr[7] = (uint32_t)v; }
}

static void xp_flip_hook(struct CPUState* cpu, uint32_t address) {
    (void)address;
    if (cpu->gpr[31] != XP_FLIP_RA) return;
    s_xp_flips++;
    if (s_quad && !psx_modrb_resimulating()) {   /* local 3-4 players: their quarters */
        const uint32_t star = xp_star_find();
        xp_project_restore();
        xp_ranks_restore();
        /* the race's results over the cloud sky (and the star wipe that
         * opens them): the game's own screen, no quarters nor HUD over it */
        extern int tsr_results_screen(void);
        const int res = tsr_results_screen();
        static uint32_t s_star_flip;
        if (star) s_star_flip = s_xp_flips;
        /* the wipe opening on a race: its last frame has the sky without the
         * star; the quarters still drawn (the results come after a race only) */
        /* closing: a race's end (0x800A97E8) or restarting / leaving from the
         * pause (0x800A9C60 kept through the wipe) */
        const int opening = !star && s_xp_flips - s_star_flip < 4u && !psx_mod_read_byte(0x800A97E8u) &&
                            !psx_mod_read_half(0x800A9C60u);
        if (res && !star && !opening) return;
        /* the star wipe (and the results' sky it opens on): what the game
         * drew from the first of them on, again over the quarters */
        const uint32_t over = star || res ? xp_overlay_find(star) : 0u;
        for (int p = 2; p < 2 + xp_players() && p < (int)psx_mod_read_byte(XP_KART_COUNT); ++p)
            if (!psx_mod_sandbox_call(cpu, xp_quad_pass, (void*)(uintptr_t)p) && s_xp_refused++ < 4u) {
                fprintf(stdout, "TSR ONLINE: quarter of player %d not drawn (sandbox refused)\n", p + 1);
                fflush(stdout);
            }
        /* during a wipe too (the countdown under the star): the star drawn again over it */
        if (!res || star || opening) (void)psx_mod_sandbox_call(cpu, xp_quad_hud_pass, NULL);
        if (over) (void)psx_mod_sandbox_call(cpu, xp_star_pass, (void*)(uintptr_t)over);
        return;
    }
    const int k = xp_view_kart();
    if (k < 0) {
        s_xp_cam_ok = 0;
        /* the character select: players 3-4's picks under it */
        if (s_xp_online && s_xp_text_ok && s_xp_flips - s_xp_charsel_seen < 4u && !psx_modrb_resimulating())
            (void)psx_mod_sandbox_call(cpu, xp_charsel_pass, NULL);
        return;
    }
    if (psx_modrb_resimulating()) return;
    if (!psx_mod_sandbox_call(cpu, xp_view_pass, (void*)(uintptr_t)k) && s_xp_refused++ < 4u) {
        fprintf(stdout, "TSR ONLINE: player view of kart %d not drawn (sandbox refused)\n", k);
        fflush(stdout);
    }
}

int g_tsr_online_pads;   /* tsr_settings.c: its pads come from here */
/* The "Online play" feature is on: the buttons, the menu and the view. */
static int s_active;
static void online_activate(void) {
    if (s_active) return;
    s_active = 1;
    if (env_on("TSR_XP_FAKE4")) { s_xp_fake4 = 1; xp_session(4, 0); if (env_on("TSR_XP_DRIVE")) s_xp_view = 2; }   /* test */
    fprintf(stdout, "TSR ONLINE PLAY ACTIVATED\n");
    fflush(stdout);
#if defined(_WIN32)
    psx_mod_set_pad_hook(online_pads);
    g_tsr_online_pads = 1;
    psx_mod_set_program_hook(far_words_loaded);
#endif
    psx_mod_add_linked_list_hook(tsr_online_list_hook);
    /* tests: started by the environment */
    const char* v;
    const char* role = getenv("TSR_ONLINE");
    if (!role || !role[0]) return;
    int port = TSR_ONLINE_PORT;
    if ((v = getenv("TSR_ONLINE_PORT")) && atoi(v) > 0) port = atoi(v);
    if (!strcmp(role, "host")) tsr_online_host(port);
    else if (!strcmp(role, "join"))
        tsr_online_join((v = getenv("TSR_ONLINE_ADDR")) && v[0] ? v : "127.0.0.1", port);
}

static void online_setup(void) {
#if defined(_WIN32)
    InitializeCriticalSection(&s_req_lock);
#endif
    const char* view = getenv("TSR_ONLINE_VIEW");   /* test: one view without the network */
    if (view && (view[0] == '0' || view[0] == '1')) s_view = view[0] - '0';
    const char* v;
    if ((v = getenv("TSR_ONLINE_DELAY")) && v[0] && atoi(v) >= 0 && atoi(v) <= MAX_DELAY) {
        s_delay = atoi(v);
        s_delay_fixed = 1;
    }
    (void)psx_mod_register_activation_plugin("toystoryracer.online", online_activate);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", TEXT_FN, online_text_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", FRAME_START_FN, online_frame_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_AI_FN, xp_ai_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_FLIP_NEXT_FN, xp_flip_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_DRAW_SEQ, xp_draw_seq_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_RENDER_FN, xp_render_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SET_OFFSET, xp_set_offset_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_PROJECT_FN, xp_project_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SCENE_CLIP, xp_scene_clip_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_FULL_ENV_FN, xp_full_env_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_CHARSEL, xp_charsel_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SCENE_DRAW, xp_scene_draw_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_CACHE_ALLOC, xp_cache_alloc_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_CAN_PICK, xp_can_pick_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SEL_INIT, xp_sel_init_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SEL_CONFIRM, xp_sel_confirm_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SEL_STEP, xp_sel_step_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SEL_CAMERA, xp_sel_camera_hook);
    /* players 3-4 are this plugin's (the launcher sets up their controllers,
     * game.toml players = 4): the game itself keeps two ports, no multitap */
    psx_mod_set_offline_port_ceiling(2);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_KART_INIT, xp_kart_init_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_SOUND_FN, xp_sound_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_ONCE_FN, xp_voice_play_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", XP_RAND_FN, xp_voice_extra_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", SKETCH_FN, sketch_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", SKETCH_NEXT_FN, sketch_hook);
    (void)psx_mod_register_function_entry_plugin("toystoryracer.online", FACES_FN, faces_hook);
}

PSX_MOD_CONSTRUCTOR(psx_register_tsr_online_plugin) {
    online_setup();
}
