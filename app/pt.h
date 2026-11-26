/*
 * Port Testing: shared declarations.
 *
 * Two cameras play each other by themselves so their traffic can be watched and measured:
 * Pong over UDP (30 small datagrams a second each way) and Battleship over TCP (one short text line per
 * shot). Plus an instant port check. Matches are agreed over a signed control connection (TCP, default
 * 5300): every message carries an HMAC-SHA256 under the pair code typed on both cameras.
 *
 * Threads: the GLib main loop (timers, events), the web thread (ACAP.c FastCGI, one request at a time),
 * the control listener, one thread per match, one per port check. Shared state is behind the locks named
 * in each file.
 */
#ifndef PT_H
#define PT_H

#include <glib.h>
#include <stdint.h>
#include "cJSON.h"

#define APP_PACKAGE "port_testing"
#define APP_NAME    "Port Testing"

#define MAX_CAMERAS     20
#define MAX_RESULTS     50
#define RESULT_DAYS     30
#define MAX_WIRE        200
#define CEILING_MINUTES 15
#define PAIR_MIN        16
#define PAIR_MAX        128

/*------------------------------------------------------------ settings (main.c) */
typedef struct {
	int controlPort, battleshipPort, pongPort;
	int defaultMinutes, longestMinutes;
	int troubleRttMs;      /* Link trouble: round trip over this, */
	double troubleLossPct; /* or more of the updates lost than this, for 10 s */
} PtSettings;
void pt_settings(PtSettings* out);   /* a copy of the current settings */

/*------------------------------------------------------------ crypto.c */
void pt_random(void* buf, size_t len);
gchar* pt_random_hex(size_t bytes);
/* HMAC-SHA256 of data under key, written to out (32 bytes) */
void pt_hmac(const void* key, size_t keyLen, const void* data, size_t len, uint8_t out[32]);
gchar* pt_hmac_hex(const char* key, const char* data);
gboolean pt_equal_hex(const char* a, const char* b);   /* constant time */
/* The match key: HMAC(HMAC(pair code, "port-testing v1"), "match:" id ":" nonceA ":" nonceB) */
void pt_match_key(const char* pairCode, const char* matchId, const char* nonceA, const char* nonceB, uint8_t key[32]);
/* AES-256-GCM; sealed = 12-byte nonce, ciphertext, 16-byte tag. Return the length, or -1. */
int pt_seal(const uint8_t key[32], const uint8_t* plain, int len, uint8_t* out, int outMax);
int pt_open(const uint8_t key[32], const uint8_t* sealed, int len, uint8_t* out, int outMax);

/*------------------------------------------------------------ net.c */
/* Allowed networks: "10.0.0.0/8, 192.168.1.10-192.168.1.50". Returns NULL when good, else the reason. */
gchar* pt_networks_check(const char* text);
void pt_networks_set(const char* text);
gboolean pt_allowed(const char* ip);           /* an IPv4 or IPv6 address in the allowed networks */
/* Resolves a name or address to one address text (IPv4 first); NULL and *why on failure */
gchar* pt_resolve(const char* host, gchar** why);
double pt_now_ms(void);                        /* monotonic milliseconds */
/* Connects with a timeout; returns the socket or -1 with errno-based words in *why ("Refused", "No answer in 2 s") */
int pt_tcp_connect(const char* ip, int port, int timeoutMs, double* tookMs, gchar** why, int* refused);
int pt_line_write(int fd, const char* line);   /* writes line + "\n"; 0 on success */
/* Reads one line (without "\n") within timeoutMs; NULL on timeout, close or too long. g_free it. */
gchar* pt_line_read(int fd, int timeoutMs, char* buf, size_t bufLen, size_t* have);
gboolean pt_good_address_text(const char* s);  /* letters, digits, . - : only, 1-253 chars */

/*------------------------------------------------------------ peers.c: other cameras and the control port */
typedef struct {
	gchar* id;
	gchar* name;
	gchar* address;
	gboolean enabled;
	gboolean pairSet;
	/* live, not saved */
	gchar* state;     /* "Reachable", "Not answering", "Wrong pair code", "Busy", "Not allowed", "Checking", "Disabled", "No pair code" */
	double rttMs;     /* last hello, -1 none */
	gint64 seenAt;    /* unix seconds of the last good answer */
	int failed;       /* hellos in a row that got no good answer */
	double clockGapS; /* its clock minus this camera's, in seconds (when clockKnown) */
	gboolean clockKnown;
} PtCamera;

/* Signed messages more than this far from the receiver's clock are refused, so a recorded message
 * can't be played again later. Devices warn from CLOCK_WARN_S on. */
#define CLOCK_LIMIT_S 120
#define CLOCK_WARN_S  60
gchar* pt_gap_words(double seconds);             /* "4 min 34 s" */
/* After pt_control_call on the same thread: the other device's clock minus this one's, when its answer said */
gboolean pt_control_clock_gap(double* gapS);

void pt_peers_init(void);
cJSON* pt_cameras_json(gboolean withLive);       /* for the page and configio (never the pair codes) */
gchar* pt_cameras_check(cJSON* list, cJSON* notes);  /* validation; may fill ids; NULL when good */
int pt_cameras_apply(cJSON* list);               /* saves; items may carry "pairCode" (new code) */
/* Copies the camera's address and pair code; FALSE when not found, disabled or without a code */
gboolean pt_camera_lookup(const char* idOrName, gchar** id, gchar** name, gchar** address, gchar** pairCode, gchar** why);
gchar* pt_camera_name_for_ip(const char* ip);    /* the enabled camera at that address, or NULL */
void pt_peers_hello_now(const char* id);         /* Test: a signed hello now; result in the camera's state */
double pt_peers_hello_sync(const char* id, gchar** why);   /* the same, waiting; round trip ms or -1 */
void pt_control_restart(void);                   /* the control port setting changed */
/* Signed request to another camera's control port; returns the parsed answer or NULL with *why */
cJSON* pt_control_call(const char* address, const char* pairCode, cJSON* request, int timeoutMs, double* rttMs, gchar** why);
void pt_peers_trouble(GString* names);           /* names of enabled cameras not answering (3 hellos) */

/*------------------------------------------------------------ match.c: one match at a time */
typedef struct {
	gchar* camera;       /* the other camera's name */
	gchar* cameraId;
	gchar* address;
	gchar* game;         /* "pong" or "battleship" */
	gchar* speed;        /* battleship: slow, normal, fast */
	int minutes;
	gboolean encrypt;
	gboolean host;       /* this camera hosts (was invited) */
	gchar* id;           /* match id */
	uint8_t key[32];     /* per-match key */
	gchar* who;          /* camera user who started it, or "Data Bender", or the other camera */
} PtMatchSpec;

void pt_match_init(void);
/* Start from this camera: invites the other one. Returns NULL when started, else why (g_free). */
gchar* pt_match_start(const char* camera, const char* game, int minutes, const char* speed, gboolean encrypt, const char* who, int* conflict);
/* The other camera invited this one (control thread). Returns NULL when accepted, else why. */
gchar* pt_match_accept(const char* fromIp, const char* cameraId, const char* cameraName, const char* pairCode, cJSON* invite, cJSON* answer);
void pt_match_stop(const char* who, gboolean tellPeer);
void pt_match_remote_stop(const char* matchId);
gboolean pt_match_busy(void);
cJSON* pt_match_state(void);         /* the live state for the page */
cJSON* pt_match_state_since(long wireSince);   /* the same, with only the wire lines after wireSince */
cJSON* pt_results_json(void);
void pt_results_clear(const char* who);
void pt_result_add(cJSON* result);   /* takes it */
cJSON* pt_metrics_json(void);        /* for Resource Monitor */
gchar* pt_metrics_prom(void);

/* Games (pong.c, battleship.c), run on the match thread. They report through PtLive and return
 * the winner side: 1 this camera, 2 the other camera, 0 none (time up, stopped, error). */
typedef struct PtLive PtLive;
int pt_play_pong(PtMatchSpec* m, int fd, const char* peerIp, int peerPort, PtLive* live, volatile int* stop, gchar** why);
int pt_play_battleship(PtMatchSpec* m, int fd, PtLive* live, volatile int* stop, gchar** why);

/* Reports from the games (match.c) */
void pt_live_pong(PtLive* live, int ballX, int ballY, double vx, double vy, int left, int right, int scoreL, int scoreR, double rttMs, int lost10s, long bytesOut, long sent, long lostTotal);
void pt_live_shot(PtLive* live, gboolean mine, const char* cell, const char* result);
void pt_live_fleet(PtLive* live, const char* const* cells, int n);
void pt_live_wire(PtLive* live, gboolean fromMe, const char* text, int bytes);
void pt_live_battleship_rtt(PtLive* live, double rttMs);
double pt_live_elapsed(PtLive* live);

/*------------------------------------------------------------ check.c: the instant port check */
void pt_check_init(void);
/* Runs a check (blocking, on the web thread; at most 10 tries of up to 2 s) and returns its result */
cJSON* pt_check_run(const char* address, const char* proto, int port, int repeat, const char* who, gchar** why);
/* UDP echo on request of a paired camera (control thread) */
gchar* pt_check_udp_listen(int port, const char* fromIp, int seconds);

/*------------------------------------------------------------ events.c: camera events for Data Bender and VMSs */
void pt_events_init(void);
void pt_event_playing(gboolean on, const char* camera, const char* game);
void pt_event_trouble(gboolean on, const char* camera, const char* game, double rttMs, int lost);
void pt_event_won(const char* camera, const char* game, const char* score);

#endif
