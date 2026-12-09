/* mp_net.h - pi-lobby client for SM64pi's online play (see pi/mp.c).
 *
 * One TCP connection to the lobby and relay server, pi.munden.org:27007 (protocol: pi-games server/pi-lobby/PROTOCOL.md).
 * Non-blocking BSD sockets; the name lookup and connect run on a short-lived thread. Everything is driven from the
 * game thread by calling net_pump() once a frame (more often while a match waits for input). */
#ifndef MP_NET_H
#define MP_NET_H

#include <stdint.h>

#define NET_HOST "pi.munden.org"
#define NET_PORT 27007
#define NET_NAME_LEN 16
#define NET_TITLE_LEN 24
#define NET_MAX_PLAYERS 4
#define NET_MAX_SETTINGS 64
#define NET_MAX_LOBBIES 20

enum { NETC_OFF = 0, NETC_CONNECTING, NETC_ONLINE, NETC_ERROR };

typedef struct { uint32_t id; uint8_t players, max, state; char title[NET_TITLE_LEN + 1], host[NET_NAME_LEN + 1]; } NetLobbyInfo;
typedef struct { uint8_t slot, ready; char name[NET_NAME_LEN + 1]; } NetMember;
typedef struct {
    int valid;                              /* 1 while we are inside a lobby */
    uint32_t id;
    uint8_t your_slot, host_slot, max, state, n;
    NetMember m[NET_MAX_PLAYERS];           /* n entries, in slot order */
    uint8_t settings_len, settings[NET_MAX_SETTINGS];
} NetLobby;
typedef struct { uint32_t seed; uint8_t players, your_player, settings_len, settings[NET_MAX_SETTINGS]; } NetStart;
typedef struct {
    void (*on_input)(int player, const uint8_t *data, int len);
    void (*on_drop)(int player);
} NetSink;

int net_start(const char *host, int port, const char *name, uint32_t build_id);   /* returns at once */
int net_adopt(int fd, const uint8_t *rx, int rx_len);       /* take over a connection that is already past WELCOME */
int net_detach(uint8_t *rx, int rx_max, int *rx_len);       /* give the connection away (for exec): returns the fd */
void net_stop(void);
int net_pump(void);                                         /* returns the state */
int net_state(void);
const char *net_error(void);

void net_send_list(void);
void net_send_create(int max_players, const char *title);
void net_send_join(uint32_t lobby_id);
void net_send_leave(void);
void net_send_settings(const uint8_t *data, int len);
void net_send_ready(int ready);
void net_send_start(void);
void net_send_end(void);
void net_send_input(const uint8_t *data, int len);

const NetLobbyInfo *net_lobbies(int *n);
const NetLobby *net_lobby(void);
int net_take_start(NetStart *out);                          /* 1 once when START arrived */
int net_take_ended(void);                                   /* 1 once when ENDED arrived */
int net_take_server_error(char *text, int text_len);        /* 1 once when ERROR arrived while online */
void net_set_sink(const NetSink *sink);

#endif
