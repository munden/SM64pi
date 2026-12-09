/* mp_net.c - pi-lobby client. See mp_net.h. Added to sm64ex by SM64pi's build (pi/apply.sh); not part of sm64ex. */
#include "mp_net.h"

#if defined(_WIN32) || defined(TARGET_WEB)

int net_start(const char *h, int p, const char *n, uint32_t b) { (void)h; (void)p; (void)n; (void)b; return -1; }
int net_adopt(int fd, const uint8_t *rx, int n) { (void)fd; (void)rx; (void)n; return -1; }
int net_detach(uint8_t *rx, int m, int *n) { (void)rx; (void)m; (void)n; return -1; }
void net_stop(void) {}
int net_pump(void) { return NETC_OFF; }
int net_state(void) { return NETC_OFF; }
const char *net_error(void) { return "online play is not available on this platform"; }
void net_send_list(void) {}
void net_send_create(int m, const char *t) { (void)m; (void)t; }
void net_send_join(uint32_t i) { (void)i; }
void net_send_leave(void) {}
void net_send_settings(const uint8_t *d, int l) { (void)d; (void)l; }
void net_send_ready(int r) { (void)r; }
void net_send_start(void) {}
void net_send_end(void) {}
void net_send_input(const uint8_t *d, int l) { (void)d; (void)l; }
const NetLobbyInfo *net_lobbies(int *n) { if (n) *n = 0; return 0; }
const NetLobby *net_lobby(void) { static NetLobby l; return &l; }
int net_take_start(NetStart *o) { (void)o; return 0; }
int net_take_ended(void) { return 0; }
int net_take_server_error(char *t, int l) { (void)t; (void)l; return 0; }
void net_set_sink(const NetSink *s) { (void)s; }

#else

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

enum {
    C_HELLO = 1, C_LIST, C_CREATE, C_JOIN, C_LEAVE, C_SETTINGS, C_READY, C_START, C_INPUT, C_END, C_PING,
    S_WELCOME = 64, S_ERROR, S_LOBBIES, S_LOBBY, S_START, S_INPUT, S_DROP, S_PONG, S_ENDED
};

#define RX_MAX 8192
#define TX_MAX 16384

static struct {
    int state, fd, port;
    char err[128], host[128], name[NET_NAME_LEN + 1];
    uint32_t build_id;

    pthread_t thr;                 /* connect thread */
    int thr_on;
    volatile int thr_done;         /* 0 running, 1 connected, 2 failed */
    volatile int thr_fd;
    char thr_err[128];

    uint8_t rx[RX_MAX], tx[TX_MAX];
    int rx_len, tx_len;
    uint64_t last_ping, last_rx;
    uint32_t ping_token;

    NetLobbyInfo lobbies[NET_MAX_LOBBIES];
    int n_lobbies;
    NetLobby lobby;
    int got_start, got_ended, got_err;
    NetStart start;
    char err_text[96];
    NetSink sink;
} N = { .fd = -1, .thr_fd = -1 };

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void set_err(const char *s) {
    snprintf(N.err, sizeof N.err, "%s", s);
    N.state = NETC_ERROR;
    if (N.fd >= 0) { close(N.fd); N.fd = -1; }
    N.lobby.valid = 0;
}

static void *connect_thread(void *arg) {
    (void)arg;
    char port[16];
    struct addrinfo hints, *res = NULL, *ai;
    int fd = -1;
    snprintf(port, sizeof port, "%d", N.port);
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(N.host, port, &hints, &res) != 0 || !res) {
        snprintf(N.thr_err, sizeof N.thr_err, "cannot find %s", N.host);
        N.thr_done = 2;
        return NULL;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s < 0) continue;
        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
        int rc = connect(s, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {                      /* wait up to 8 s */
            fd_set wf;
            struct timeval tv = { 8, 0 };
            FD_ZERO(&wf);
            FD_SET(s, &wf);
            if (select(s + 1, NULL, &wf, NULL, &tv) > 0) {
                int soerr = 0;
                socklen_t sl = sizeof soerr;
                getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &sl);
                rc = soerr ? -1 : 0;
            } else rc = -1;
        }
        if (rc == 0) { fd = s; break; }
        close(s);
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(N.thr_err, sizeof N.thr_err, "cannot reach %s", N.host);
        N.thr_done = 2;
        return NULL;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    N.thr_fd = fd;
    N.thr_done = 1;
    return NULL;
}

static void tx_msg(uint8_t type, const void *payload, int len) {
    if (N.state == NETC_ERROR || N.state == NETC_OFF) return;
    if (N.tx_len + 3 + len > TX_MAX) { set_err("the connection is too slow"); return; }
    uint16_t l = (uint16_t)(len + 1);
    N.tx[N.tx_len++] = (uint8_t)(l & 255);
    N.tx[N.tx_len++] = (uint8_t)(l >> 8);
    N.tx[N.tx_len++] = type;
    if (len) memcpy(N.tx + N.tx_len, payload, (size_t)len);
    N.tx_len += len;
}

static void flush_tx(void) {
    while (N.fd >= 0 && N.tx_len > 0) {
        ssize_t n = send(N.fd, N.tx, (size_t)N.tx_len, MSG_NOSIGNAL);
        if (n > 0) { memmove(N.tx, N.tx + n, (size_t)(N.tx_len - n)); N.tx_len -= (int)n; }
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        else if (n < 0 && errno == EINTR) continue;
        else { set_err("the connection was lost"); return; }
    }
}

static void cstr(char *dst, int dst_len, const uint8_t *src, int src_len) {
    int n = src_len < dst_len - 1 ? src_len : dst_len - 1, i;
    for (i = 0; i < n && src[i]; i++) dst[i] = (src[i] >= 32 && src[i] < 127) ? (char)src[i] : '?';
    dst[i] = 0;
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void handle(uint8_t type, const uint8_t *p, int len) {
    int i;
    switch (type) {
        case S_WELCOME:
            if (len >= 5) N.state = NETC_ONLINE;
            break;
        case S_ERROR: {
            char t[96];
            cstr(t, sizeof t, p + 1, len > 1 ? len - 1 : 0);
            if (N.state == NETC_CONNECTING) set_err(t[0] ? t : "the server refused the connection");
            else { N.got_err = 1; snprintf(N.err_text, sizeof N.err_text, "%s", t); }
            break;
        }
        case S_LOBBIES:
            if (len >= 1) {
                int n = p[0];
                N.n_lobbies = 0;
                for (i = 0; i < n && N.n_lobbies < NET_MAX_LOBBIES; i++) {
                    const uint8_t *q = p + 1 + i * 47;
                    if (1 + (i + 1) * 47 > len) break;
                    NetLobbyInfo *L = &N.lobbies[N.n_lobbies++];
                    L->id = rd32(q);
                    L->players = q[4]; L->max = q[5]; L->state = q[6];
                    cstr(L->title, sizeof L->title, q + 7, NET_TITLE_LEN);
                    cstr(L->host, sizeof L->host, q + 31, NET_NAME_LEN);
                }
            }
            break;
        case S_LOBBY:
            if (len >= 10) {
                NetLobby *L = &N.lobby;
                int n, off = 9;
                memset(L, 0, sizeof *L);
                L->id = rd32(p);
                L->your_slot = p[4]; L->host_slot = p[5]; L->max = p[6]; L->state = p[7];
                n = p[8] > NET_MAX_PLAYERS ? NET_MAX_PLAYERS : p[8];
                for (i = 0; i < n && off + 18 <= len; i++, off += 18) {
                    L->m[i].slot = p[off]; L->m[i].ready = p[off + 1];
                    cstr(L->m[i].name, sizeof L->m[i].name, p + off + 2, NET_NAME_LEN);
                }
                L->n = (uint8_t)i;
                if (off < len) {
                    int sl = p[off++];
                    if (sl > NET_MAX_SETTINGS) sl = NET_MAX_SETTINGS;
                    if (off + sl > len) sl = len - off;
                    memcpy(L->settings, p + off, (size_t)sl);
                    L->settings_len = (uint8_t)sl;
                }
                L->valid = 1;
            }
            break;
        case S_START:
            if (len >= 7) {
                int sl = p[6] > NET_MAX_SETTINGS ? NET_MAX_SETTINGS : p[6];
                if (7 + sl > len) sl = len - 7;
                memset(&N.start, 0, sizeof N.start);
                N.start.seed = rd32(p);
                N.start.players = p[4]; N.start.your_player = p[5];
                N.start.settings_len = (uint8_t)sl;
                memcpy(N.start.settings, p + 7, (size_t)sl);
                N.got_start = 1;
                N.lobby.state = 1;
            }
            break;
        case S_INPUT:
            if (len >= 2 && N.sink.on_input) N.sink.on_input(p[0], p + 1, len - 1);
            break;
        case S_DROP:
            if (len >= 1 && N.sink.on_drop) N.sink.on_drop(p[0]);
            break;
        case S_ENDED:
            N.got_ended = 1;
            break;
        default:
            break;
    }
}

static void reset_session(void) {
    memset(&N.lobby, 0, sizeof N.lobby);
    N.n_lobbies = 0;
    N.err[0] = 0;
    N.rx_len = N.tx_len = 0;
    N.got_start = N.got_ended = N.got_err = 0;
    N.last_rx = N.last_ping = now_ms();
}

int net_start(const char *host, int port, const char *name, uint32_t build_id) {
    net_stop();
    reset_session();
    snprintf(N.host, sizeof N.host, "%s", host && *host ? host : NET_HOST);
    N.port = port > 0 ? port : NET_PORT;
    snprintf(N.name, sizeof N.name, "%s", name && *name ? name : "PLAYER");
    N.build_id = build_id;
    N.thr_done = 0;
    N.thr_fd = -1;
    N.state = NETC_CONNECTING;
    if (pthread_create(&N.thr, NULL, connect_thread, NULL) != 0) { set_err("cannot start the network thread"); return -1; }
    N.thr_on = 1;
    return 0;
}

int net_adopt(int fd, const uint8_t *rx, int rx_len) {
    net_stop();
    reset_session();
    if (fd < 0 || fcntl(fd, F_GETFL, 0) < 0) { set_err("the connection was lost"); return -1; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    N.fd = fd;
    N.state = NETC_ONLINE;
    if (rx && rx_len > 0 && rx_len <= RX_MAX) { memcpy(N.rx, rx, (size_t)rx_len); N.rx_len = rx_len; }
    return 0;
}

int net_detach(uint8_t *rx, int rx_max, int *rx_len) {
    int fd = N.fd;
    if (fd < 0 || N.state != NETC_ONLINE) return -1;
    for (int i = 0; i < 200 && N.tx_len > 0 && N.fd >= 0; i++) { flush_tx(); if (N.tx_len > 0) usleep(1000); }
    if (N.fd < 0 || N.rx_len > rx_max) return -1;
    memcpy(rx, N.rx, (size_t)N.rx_len);
    *rx_len = N.rx_len;
    fcntl(fd, F_SETFD, 0);                                          /* survives exec */
    N.fd = -1;
    N.state = NETC_OFF;
    return fd;
}

void net_stop(void) {
    if (N.thr_on) { pthread_join(N.thr, NULL); N.thr_on = 0; }
    if (N.thr_fd >= 0 && N.fd < 0) close(N.thr_fd);
    N.thr_fd = -1;
    if (N.fd >= 0) { flush_tx(); close(N.fd); N.fd = -1; }
    N.state = NETC_OFF;
    N.err[0] = 0;
    N.lobby.valid = 0;
    N.tx_len = N.rx_len = 0;
}

int net_state(void) { return N.state; }
const char *net_error(void) { return N.state == NETC_ERROR ? N.err : ""; }

int net_pump(void) {
    uint64_t now = now_ms();

    if (N.state == NETC_CONNECTING && N.fd < 0 && N.thr_done) {
        pthread_join(N.thr, NULL);
        N.thr_on = 0;
        if (N.thr_done == 1) {
            uint8_t hello[21];
            N.fd = N.thr_fd;
            N.thr_fd = -1;
            fcntl(N.fd, F_SETFD, FD_CLOEXEC);
            hello[0] = 1;
            wr32(hello + 1, N.build_id);
            memset(hello + 5, 0, 16);
            memcpy(hello + 5, N.name, strlen(N.name) < 16 ? strlen(N.name) : 16);
            tx_msg(C_HELLO, hello, 21);
            N.last_rx = N.last_ping = now;
        } else set_err(N.thr_err);
    }
    if (N.fd < 0) return N.state;

    flush_tx();
    if (N.fd < 0) return N.state;

    for (;;) {
        ssize_t n = recv(N.fd, N.rx + N.rx_len, (size_t)(RX_MAX - N.rx_len), 0);
        if (n > 0) {
            N.rx_len += (int)n;
            N.last_rx = now;
        } else if (n == 0) { set_err("the server closed the connection"); return N.state; }
        else if (errno == EINTR) continue;
        else if (errno != EAGAIN && errno != EWOULDBLOCK) { set_err("the connection was lost"); return N.state; }

        int off = 0;
        while (N.rx_len - off >= 2) {
            int l = N.rx[off] | (N.rx[off + 1] << 8);
            if (l < 1 || l > 1024) { set_err("bad data from the server"); return N.state; }
            if (N.rx_len - off < 2 + l) break;
            handle(N.rx[off + 2], N.rx + off + 3, l - 1);
            if (N.fd < 0) return N.state;
            off += 2 + l;
        }
        if (off) { memmove(N.rx, N.rx + off, (size_t)(N.rx_len - off)); N.rx_len -= off; }
        if (n <= 0) break;
    }

    if (N.state == NETC_ONLINE && now - N.last_ping > 3000) {
        uint8_t t[4];
        wr32(t, ++N.ping_token);
        tx_msg(C_PING, t, 4);
        N.last_ping = now;
        flush_tx();
    }
    if (N.state == NETC_CONNECTING && N.fd >= 0 && now - N.last_rx > 10000) set_err("the server did not answer");
    else if (N.state == NETC_ONLINE && now - N.last_rx > 25000) set_err("the server stopped answering");
    return N.state;
}

void net_send_list(void) { tx_msg(C_LIST, NULL, 0); flush_tx(); }
void net_send_create(int max_players, const char *title) {
    uint8_t b[25];
    b[0] = (uint8_t)(max_players < 2 ? 2 : max_players > 4 ? 4 : max_players);
    memset(b + 1, 0, 24);
    if (title) memcpy(b + 1, title, strlen(title) < 24 ? strlen(title) : 24);
    tx_msg(C_CREATE, b, 25);
    flush_tx();
}
void net_send_join(uint32_t id) { uint8_t b[4]; wr32(b, id); tx_msg(C_JOIN, b, 4); flush_tx(); }
void net_send_leave(void) { tx_msg(C_LEAVE, NULL, 0); flush_tx(); N.lobby.valid = 0; }
void net_send_settings(const uint8_t *d, int len) { tx_msg(C_SETTINGS, d, len > NET_MAX_SETTINGS ? NET_MAX_SETTINGS : len); flush_tx(); }
void net_send_ready(int ready) { uint8_t b = ready ? 1 : 0; tx_msg(C_READY, &b, 1); flush_tx(); }
void net_send_start(void) { tx_msg(C_START, NULL, 0); flush_tx(); }
void net_send_end(void) { tx_msg(C_END, NULL, 0); flush_tx(); }
void net_send_input(const uint8_t *d, int len) { if (len >= 1) { tx_msg(C_INPUT, d, len > 256 ? 256 : len); flush_tx(); } }

const NetLobbyInfo *net_lobbies(int *n) { if (n) *n = N.n_lobbies; return N.lobbies; }
const NetLobby *net_lobby(void) { return &N.lobby; }
int net_take_start(NetStart *out) { if (!N.got_start) return 0; N.got_start = 0; if (out) *out = N.start; return 1; }
int net_take_ended(void) { if (!N.got_ended) return 0; N.got_ended = 0; return 1; }
int net_take_server_error(char *text, int text_len) {
    if (!N.got_err) return 0;
    N.got_err = 0;
    if (text && text_len > 0) snprintf(text, (size_t)text_len, "%s", N.err_text);
    return 1;
}
void net_set_sink(const NetSink *sink) { if (sink) N.sink = *sink; else memset(&N.sink, 0, sizeof N.sink); }

#endif
