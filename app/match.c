/*
 * match.c: one match at a time, its live state for the page, results, events and metrics.
 *
 * Starting: this camera invites the other over the signed control port ("invite": match id, game,
 * length, speed, Encrypt, a nonce). The invited camera hosts: it opens its game port (UDP for Pong,
 * TCP for Battleship) for this match only, answering only the inviting camera's address, and sends
 * back its own nonce. Both make the match key from the pair code and the two nonces.
 *
 * Lock: matchLock guards cur, last, results and the live numbers.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <syslog.h>
#include "pt.h"
#include "kit.h"

const char* ACAP_FILE_AppPath(void);

#define RTT_KEEP 600

struct PtLive {
	double startedMs;
	/* pong */
	int x, y, left, right, sl, sr, lost10s;
	double vx, vy;          /* the ball's speed, court units per update (30 a second) */
	double pongAt;          /* when the numbers above were last set (pt_now_ms) */
	long bytesOut, sent, lostTotal;
	/* battleship */
	GPtrArray* fleet;            /* cells of this camera's ships */
	GHashTable* atMe;            /* cell -> result of the other camera's shots */
	GHashTable* mine;            /* cell -> result of this camera's shots */
	gchar* lastAtMe;
	gchar* lastMine;
	int myLeft, theirLeft;
	long wireBytes;
	/* wire, newest last */
	struct { long seq; double t; gboolean me; gchar* text; int bytes; } wire[MAX_WIRE];
	int wireN, wireHead;
	long wireSeq;
	/* round trips */
	double rtt;
	double rtts[RTT_KEEP];
	int rttN, rttHead;
	double rttMax, rttSum;
	long rttCount;
	/* link trouble */
	double overSince, underSince;
	gboolean trouble;
};

typedef struct {
	PtMatchSpec spec;
	PtLive live;
	int fd;                 /* game socket (host: listener for Battleship until it accepts) */
	gchar* peerIp;
	int peerPort;
	volatile int stop;
	gboolean over;
	gchar* endMessage;
	int winner;             /* 1 this camera, 2 the other */
	gint64 startedAt, endedAt;
	gchar* stoppedBy;
} Match;

static GMutex matchLock;
static Match* cur = NULL;          /* playing now, or the last one (over) */
static cJSON* results = NULL;      /* newest first */
static GHashTable* refused = NULL; /* camera name -> refusals in the last day (count) */
static gboolean troubleSent = FALSE;
static gchar* troubleCamera = NULL;

static gchar* data_path(const char* name) { return g_strdup_printf("%slocaldata/%s", ACAP_FILE_AppPath(), name); }

/*------------------------------------------------------------ live reports (match thread) */
static void rtt_add(PtLive* l, double ms) {
	if (ms <= 0 || ms > 60000) return;
	l->rtt = ms;
	l->rtts[l->rttHead] = ms;
	l->rttHead = (l->rttHead + 1) % RTT_KEEP;
	if (l->rttN < RTT_KEEP) l->rttN++;
	if (ms > l->rttMax) l->rttMax = ms;
	l->rttSum += ms;
	l->rttCount++;
}

static int cmp_double(const void* a, const void* b) { double d = *(const double*)a - *(const double*)b; return d < 0 ? -1 : d > 0; }

static double rtt_p95(PtLive* l) {
	if (!l->rttN) return -1;
	double tmp[RTT_KEEP];
	memcpy(tmp, l->rtts, sizeof(double) * (size_t)l->rttN);
	qsort(tmp, (size_t)l->rttN, sizeof(double), cmp_double);
	return tmp[(int)floor(0.95 * (l->rttN - 1))];
}

double pt_live_elapsed(PtLive* l) { return (pt_now_ms() - l->startedMs) / 1000.0; }

void pt_live_pong(PtLive* l, int bx, int by, double vx, double vy, int left, int right, int sl, int sr, double rttMs, int lost10s, long bytesOut, long sent, long lostTotal) {
	g_mutex_lock(&matchLock);
	l->x = bx; l->y = by; l->vx = vx; l->vy = vy; l->pongAt = pt_now_ms(); l->left = left; l->right = right; l->sl = sl; l->sr = sr;
	if (rttMs > 0 && fabs(rttMs - l->rtt) > 1e-9) rtt_add(l, rttMs);
	l->lost10s = lost10s; l->bytesOut = bytesOut; l->sent = sent; l->lostTotal = lostTotal;
	g_mutex_unlock(&matchLock);
}

void pt_live_fleet(PtLive* l, const char* const* cells, int n) {
	g_mutex_lock(&matchLock);
	for (int i = 0; i < n; i++) g_ptr_array_add(l->fleet, g_strdup(cells[i]));
	l->myLeft = n;
	l->theirLeft = 17;
	g_mutex_unlock(&matchLock);
}

void pt_live_shot(PtLive* l, gboolean mine, const char* cell, const char* result) {
	g_mutex_lock(&matchLock);
	g_hash_table_replace(mine ? l->mine : l->atMe, g_strdup(cell), g_strdup(result));
	gchar** last = mine ? &l->lastMine : &l->lastAtMe;
	g_free(*last);
	*last = g_strdup(cell);
	if (strcmp(result, "MISS") != 0) { if (mine) l->theirLeft--; else l->myLeft--; }
	g_mutex_unlock(&matchLock);
}

void pt_live_wire(PtLive* l, gboolean fromMe, const char* text, int bytes) {
	g_mutex_lock(&matchLock);
	int i;
	if (l->wireN < MAX_WIRE) i = (l->wireHead + l->wireN++) % MAX_WIRE;
	else { i = l->wireHead; g_free(l->wire[i].text); l->wireHead = (l->wireHead + 1) % MAX_WIRE; }
	l->wire[i].seq = ++l->wireSeq;
	l->wire[i].t = pt_live_elapsed(l);
	l->wire[i].me = fromMe;
	l->wire[i].text = g_strndup(text, 64);
	l->wire[i].bytes = bytes;
	l->wireBytes += bytes;
	if (fromMe) l->bytesOut += bytes;
	g_mutex_unlock(&matchLock);
}

void pt_live_battleship_rtt(PtLive* l, double ms) {
	g_mutex_lock(&matchLock);
	rtt_add(l, ms);
	g_mutex_unlock(&matchLock);
}

static void live_init(PtLive* l) {
	memset(l, 0, sizeof(*l));
	l->startedMs = pt_now_ms();
	l->fleet = g_ptr_array_new_with_free_func(g_free);
	l->atMe = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	l->mine = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	l->x = l->y = l->left = l->right = 5000;
	l->rtt = -1;
}

static void match_free(Match* m) {
	if (!m) return;
	g_free(m->spec.camera); g_free(m->spec.cameraId); g_free(m->spec.address); g_free(m->spec.game);
	g_free(m->spec.speed); g_free(m->spec.id); g_free(m->spec.who);
	memset(m->spec.key, 0, sizeof(m->spec.key));
	g_ptr_array_unref(m->live.fleet);
	g_hash_table_destroy(m->live.atMe);
	g_hash_table_destroy(m->live.mine);
	g_free(m->live.lastAtMe); g_free(m->live.lastMine);
	for (int i = 0; i < m->live.wireN; i++) g_free(m->live.wire[(m->live.wireHead + i) % MAX_WIRE].text);
	g_free(m->peerIp); g_free(m->endMessage); g_free(m->stoppedBy);
	g_free(m);
}

/*------------------------------------------------------------ results */
static void results_save_locked(void) {
	char* text = cJSON_Print(results);
	gchar* path = data_path("results.json");
	gchar* tmp = g_strconcat(path, ".new", NULL);
	if (!g_file_set_contents(tmp, text, -1, NULL) || rename(tmp, path) != 0) syslog(LOG_WARNING, "Could not save the results");
	free(text); g_free(tmp); g_free(path);
}

static void results_prune_locked(void) {
	gint64 oldest = g_get_real_time() / G_USEC_PER_SEC - RESULT_DAYS * 86400;
	for (int i = cJSON_GetArraySize(results) - 1; i >= 0; i--) {
		cJSON* r = cJSON_GetArrayItem(results, i);
		if (i >= MAX_RESULTS || cJSON_GetNumberValue(cJSON_GetObjectItem(r, "at")) < oldest) cJSON_DeleteItemFromArray(results, i);
	}
}

void pt_result_add(cJSON* r) {
	g_mutex_lock(&matchLock);
	cJSON_InsertItemInArray(results, 0, r);
	results_prune_locked();
	results_save_locked();
	g_mutex_unlock(&matchLock);
}

cJSON* pt_results_json(void) {
	g_mutex_lock(&matchLock);
	results_prune_locked();
	cJSON* copy = cJSON_Duplicate(results, 1);
	g_mutex_unlock(&matchLock);
	return copy;
}

void pt_results_clear(const char* who) {
	g_mutex_lock(&matchLock);
	cJSON_Delete(results);
	results = cJSON_CreateArray();
	results_save_locked();
	g_mutex_unlock(&matchLock);
	kit_log("Results", "Cleared", "", who);
}

static void count_refused(const char* camera) {
	g_mutex_lock(&matchLock);
	int n = GPOINTER_TO_INT(g_hash_table_lookup(refused, camera));
	g_hash_table_replace(refused, g_strdup(camera), GINT_TO_POINTER(n + 1));
	g_mutex_unlock(&matchLock);
}

/*------------------------------------------------------------ the match thread */
static gpointer match_thread(gpointer data) {
	Match* m = data;
	gchar* why = NULL;
	int winner = 0;
	if (strcmp(m->spec.game, "battleship") == 0 && m->spec.host) {
		/* wait for the joiner's connection, from its address only, up to 30 s */
		int lfd = m->fd, conn = -1;
		double until = pt_now_ms() + 30000;
		while (conn < 0 && !m->stop && pt_now_ms() < until) {
			struct pollfd p = { lfd, POLLIN, 0 };
			if (poll(&p, 1, 300) <= 0) continue;
			struct sockaddr_storage from;
			socklen_t fl = sizeof(from);
			int c = accept4(lfd, (struct sockaddr*)&from, &fl, SOCK_CLOEXEC);
			if (c < 0) continue;
			char ip[INET6_ADDRSTRLEN] = "";
			if (from.ss_family == AF_INET6) {
				struct sockaddr_in6* f6 = (struct sockaddr_in6*)&from;
				if (IN6_IS_ADDR_V4MAPPED(&f6->sin6_addr)) inet_ntop(AF_INET, &f6->sin6_addr.s6_addr[12], ip, sizeof(ip));
				else inet_ntop(AF_INET6, &f6->sin6_addr, ip, sizeof(ip));
			} else inet_ntop(AF_INET, &((struct sockaddr_in*)&from)->sin_addr, ip, sizeof(ip));
			if (strcmp(ip, m->peerIp) == 0) conn = c;
			else close(c);
		}
		close(lfd);
		m->fd = conn;
		if (conn < 0 && !m->stop) why = g_strdup_printf("%s didn't connect to TCP %d in 30 s", m->spec.camera, m->peerPort);
	}
	if (m->fd >= 0 && !m->stop) {
		if (strcmp(m->spec.game, "pong") == 0) winner = pt_play_pong(&m->spec, m->fd, m->peerIp, m->peerPort, &m->live, &m->stop, &why);
		else winner = pt_play_battleship(&m->spec, m->fd, &m->live, &m->stop, &why);
	}
	if (m->fd >= 0) close(m->fd);
	m->fd = -1;

	/* the result */
	gboolean pong = strcmp(m->spec.game, "pong") == 0;
	gchar* score = NULL;
	gchar* message;
	g_mutex_lock(&matchLock);
	if (pong) {
		int mine = m->spec.host ? m->live.sl : m->live.sr, theirs = m->spec.host ? m->live.sr : m->live.sl;
		score = g_strdup_printf("%d-%d", mine, theirs);
	} else score = g_strdup_printf("%d-%d ships' cells left", m->live.myLeft, m->live.theirLeft);
	if (winner == 1) message = g_strdup_printf("This camera won%s%s", pong ? " " : "", pong ? score : "");
	else if (winner == 2) message = g_strdup_printf("%s won%s%s", m->spec.camera, pong ? " " : "", pong ? score : "");
	else if (m->stop) message = g_strdup_printf("Stopped by %s", m->stoppedBy ? m->stoppedBy : "someone");
	else if (why) message = g_strdup(why);
	else message = g_strdup_printf("Time's up, %s", score);
	m->winner = winner;
	m->over = TRUE;
	m->endedAt = g_get_real_time() / G_USEC_PER_SEC;
	g_free(m->endMessage);
	m->endMessage = g_strdup(message);
	double p95 = rtt_p95(&m->live), avg = m->live.rttCount ? m->live.rttSum / m->live.rttCount : -1, worst = m->live.rttMax;
	long lost = m->live.lostTotal, sent = m->live.sent;
	g_mutex_unlock(&matchLock);

	cJSON* r = cJSON_CreateObject();
	cJSON_AddNumberToObject(r, "at", (double)m->startedAt);
	cJSON_AddNumberToObject(r, "end", (double)m->endedAt);
	cJSON_AddStringToObject(r, "camera", m->spec.camera);
	cJSON_AddStringToObject(r, "test", pong ? "Pong" : "Battleship");
	cJSON_AddStringToObject(r, "game", m->spec.game);
	cJSON_AddStringToObject(r, "ip", m->peerIp ? m->peerIp : "");
	cJSON_AddStringToObject(r, "proto", pong ? "UDP" : "TCP");
	cJSON_AddNumberToObject(r, "port", m->peerPort);
	cJSON_AddBoolToObject(r, "host", m->spec.host);
	cJSON_AddStringToObject(r, "result", message);
	cJSON_AddBoolToObject(r, "problem", winner == 0 && why != NULL && !m->stop);
	cJSON_AddNumberToObject(r, "seconds", (double)(m->endedAt - m->startedAt));
	if (avg >= 0) {
		cJSON_AddNumberToObject(r, "rttAvgMs", round(avg * 10) / 10);
		cJSON_AddNumberToObject(r, "rttWorstMs", round(worst * 10) / 10);
		cJSON_AddNumberToObject(r, "rttP95Ms", round(p95 * 10) / 10);
	}
	if (pong) {
		cJSON_AddNumberToObject(r, "lost", (double)lost);
		if (sent + lost > 0) cJSON_AddNumberToObject(r, "lostPct", round(1000.0 * lost / (sent + lost)) / 10);
	}
	cJSON_AddBoolToObject(r, "encrypted", m->spec.encrypt);
	pt_result_add(r);
	kit_log(m->spec.camera, "Match ended", message, NULL);
	pt_event_playing(FALSE, m->spec.camera, m->spec.game);
	if (winner == 1) pt_event_won(m->spec.camera, m->spec.game, score);
	if (why && !m->stop) count_refused(m->spec.camera);
	g_free(score); g_free(message); g_free(why);
	return NULL;
}

static void begin(Match* m) {
	m->startedAt = g_get_real_time() / G_USEC_PER_SEC;
	live_init(&m->live);
	g_mutex_lock(&matchLock);
	match_free(cur);
	cur = m;
	g_mutex_unlock(&matchLock);
	gchar* d = g_strdup_printf("%s, %d min%s%s, %s", strcmp(m->spec.game, "pong") == 0 ? "Pong" : "Battleship", m->spec.minutes,
	                           m->spec.encrypt ? ", encrypted" : ", not encrypted", m->spec.host ? ", hosted here" : "", m->spec.who ? m->spec.who : "");
	kit_log(m->spec.camera, "Match started", d, m->spec.who);
	g_free(d);
	pt_event_playing(TRUE, m->spec.camera, m->spec.game);
	GThread* t = g_thread_new("match", match_thread, m);
	g_thread_unref(t);
}

gboolean pt_match_busy(void) {
	g_mutex_lock(&matchLock);
	gboolean b = cur && !cur->over;
	g_mutex_unlock(&matchLock);
	return b;
}

static gboolean good_game(const char* g) { return g && (strcmp(g, "pong") == 0 || strcmp(g, "battleship") == 0); }
static const char* good_speed(const char* s) { return s && (!strcmp(s, "slow") || !strcmp(s, "normal") || !strcmp(s, "fast")) ? s : "normal"; }

/*------------------------------------------------------------ start (this camera invites) */
gchar* pt_match_start(const char* camera, const char* game, int minutes, const char* speed, gboolean encrypt, const char* who, int* conflict) {
	*conflict = 0;
	PtSettings s;
	pt_settings(&s);
	if (!good_game(game)) return g_strdup("Pick Pong or Battleship");
	if (minutes <= 0) minutes = s.defaultMinutes;
	if (minutes < 1 || minutes > s.longestMinutes) return g_strdup_printf("A match lasts 1 to %d minutes", s.longestMinutes);
	if (pt_match_busy()) { *conflict = 1; return g_strdup("A match is already playing. Stop it first."); }
	gchar *id = NULL, *name = NULL, *ip = NULL, *code = NULL, *why = NULL;
	if (!pt_camera_lookup(camera, &id, &name, &ip, &code, &why)) return why;

	gchar* matchId = pt_random_hex(8);
	gchar* nA = pt_random_hex(16);
	cJSON* req = cJSON_CreateObject();
	cJSON_AddStringToObject(req, "op", "invite");
	cJSON_AddStringToObject(req, "match", matchId);
	cJSON_AddStringToObject(req, "game", game);
	cJSON_AddNumberToObject(req, "minutes", minutes);
	cJSON_AddStringToObject(req, "speed", good_speed(speed));
	cJSON_AddBoolToObject(req, "encrypt", encrypt);
	cJSON_AddStringToObject(req, "nA", nA);
	double rtt = 0;
	cJSON* ans = pt_control_call(ip, code, req, 4000, &rtt, &why);
	cJSON_Delete(req);
	gchar* out = NULL;
	if (!ans) out = g_strdup_printf("%s: %s", name, why ? why : "no answer");
	else if (!cJSON_IsTrue(cJSON_GetObjectItem(ans, "ok"))) {
		const char* msg = cJSON_GetStringValue(cJSON_GetObjectItem(ans, "message"));
		out = g_strdup_printf("%s said no: %s", name, msg ? msg : "no reason given");
		if (msg && strstr(msg, "already")) *conflict = 1;
	}
	const char* nB = ans ? cJSON_GetStringValue(cJSON_GetObjectItem(ans, "nB")) : NULL;
	int port = ans ? (int)cJSON_GetNumberValue(cJSON_GetObjectItem(ans, "port")) : 0;
	if (!out && (!nB || strlen(nB) < 16 || port < 1 || port > 65535)) out = g_strdup_printf("%s answered without a port", name);

	int fd = -1;
	if (!out) {
		if (strcmp(game, "pong") == 0) {
			fd = socket(strchr(ip, ':') ? AF_INET6 : AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
			if (fd < 0) out = g_strdup_printf("Could not open a UDP socket: %s", g_strerror(errno));
		} else {
			/* the host listens already; try a few times in case it is a moment late */
			for (int i = 0; i < 10 && fd < 0; i++) {
				g_free(why); why = NULL;
				int ref = 0;
				fd = pt_tcp_connect(ip, port, 2000, NULL, &why, &ref);
				if (fd < 0) g_usleep(300000);
			}
			if (fd < 0) { out = g_strdup_printf("Could not connect to %s on TCP %d: %s", name, port, why ? why : ""); count_refused(name); }
		}
	}
	if (out) {
		if (fd >= 0) close(fd);
		if (ans) {
			/* tell the host to give its port back */
			cJSON* st = cJSON_CreateObject();
			cJSON_AddStringToObject(st, "op", "stop");
			cJSON_AddStringToObject(st, "match", matchId);
			gchar* w2 = NULL;
			cJSON_Delete(pt_control_call(ip, code, st, 2000, NULL, &w2));
			cJSON_Delete(st);
			g_free(w2);
		}
		kit_log(name ? name : camera, "Match not started", out, who);
		cJSON_Delete(ans);
		g_free(matchId); g_free(nA); g_free(id); g_free(name); g_free(ip); g_free(code); g_free(why);
		return out;
	}
	Match* m = g_new0(Match, 1);
	m->spec.camera = name; m->spec.cameraId = id; m->spec.address = g_strdup(ip);
	m->spec.game = g_strdup(game); m->spec.speed = g_strdup(good_speed(speed));
	m->spec.minutes = minutes; m->spec.encrypt = encrypt; m->spec.host = FALSE;
	m->spec.id = matchId; m->spec.who = g_strdup(who);
	pt_match_key(code, matchId, nA, nB, m->spec.key);
	m->fd = fd; m->peerIp = ip; m->peerPort = port;
	cJSON_Delete(ans);
	g_free(nA); g_free(code); g_free(why);
	begin(m);
	return NULL;
}

/*------------------------------------------------------------ accept (the other camera invited this one) */
gchar* pt_match_accept(const char* fromIp, const char* cameraId, const char* cameraName, const char* pairCode, cJSON* invite, cJSON* answer) {
	PtSettings s;
	pt_settings(&s);
	const char* game = cJSON_GetStringValue(cJSON_GetObjectItem(invite, "game"));
	const char* matchId = cJSON_GetStringValue(cJSON_GetObjectItem(invite, "match"));
	const char* nA = cJSON_GetStringValue(cJSON_GetObjectItem(invite, "nA"));
	int minutes = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(invite, "minutes"));
	if (!good_game(game)) return g_strdup("this camera doesn't know that game");
	if (!matchId || strlen(matchId) < 8 || strlen(matchId) > 64 || !nA || strlen(nA) < 16 || strlen(nA) > 64) return g_strdup("the invite is missing its match id");
	if (minutes < 1 || minutes > s.longestMinutes) return g_strdup_printf("this camera plays at most %d minutes", s.longestMinutes);
	if (pt_match_busy()) return g_strdup("a match is already playing here");

	int port = strcmp(game, "pong") == 0 ? s.pongPort : s.battleshipPort;
	int fd = socket(AF_INET6, (strcmp(game, "pong") == 0 ? SOCK_DGRAM : SOCK_STREAM) | SOCK_CLOEXEC, 0);
	int one = 1, zero = 0;
	struct sockaddr_in6 a = { 0 };
	a.sin6_family = AF_INET6;
	a.sin6_port = htons(port);
	a.sin6_addr = in6addr_any;
	if (fd >= 0) {
		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));
	}
	if (fd < 0 || bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || (strcmp(game, "battleship") == 0 && listen(fd, 2) != 0)) {
		gchar* w = g_strdup_printf("this camera could not open %s %d (%s)", strcmp(game, "pong") == 0 ? "UDP" : "TCP", port, g_strerror(errno));
		if (fd >= 0) close(fd);
		return w;
	}
	gchar* nB = pt_random_hex(16);
	Match* m = g_new0(Match, 1);
	m->spec.camera = g_strdup(cameraName); m->spec.cameraId = g_strdup(cameraId); m->spec.address = g_strdup(fromIp);
	m->spec.game = g_strdup(game); m->spec.speed = g_strdup(good_speed(cJSON_GetStringValue(cJSON_GetObjectItem(invite, "speed"))));
	m->spec.minutes = minutes; m->spec.encrypt = cJSON_IsTrue(cJSON_GetObjectItem(invite, "encrypt"));
	m->spec.host = TRUE; m->spec.id = g_strdup(matchId);
	m->spec.who = g_strdup(cameraName);
	pt_match_key(pairCode, matchId, nA, nB, m->spec.key);
	m->fd = fd; m->peerIp = g_strdup(fromIp); m->peerPort = port;
	cJSON_AddStringToObject(answer, "nB", nB);
	cJSON_AddNumberToObject(answer, "port", port);
	g_free(nB);
	begin(m);
	return NULL;
}

/*------------------------------------------------------------ stop */
void pt_match_stop(const char* who, gboolean tellPeer) {
	gchar *ip = NULL, *code = NULL, *matchId = NULL, *camId = NULL;
	g_mutex_lock(&matchLock);
	if (cur && !cur->over) {
		g_free(cur->stoppedBy);
		cur->stoppedBy = g_strdup(who ? who : "someone");
		cur->stop = 1;
		matchId = g_strdup(cur->spec.id);
		camId = g_strdup(cur->spec.cameraId);
	}
	g_mutex_unlock(&matchLock);
	if (!matchId) return;
	if (tellPeer) {
		gchar* why = NULL;
		if (pt_camera_lookup(camId, NULL, NULL, &ip, &code, &why)) {
			cJSON* st = cJSON_CreateObject();
			cJSON_AddStringToObject(st, "op", "stop");
			cJSON_AddStringToObject(st, "match", matchId);
			g_free(why); why = NULL;
			cJSON_Delete(pt_control_call(ip, code, st, 2000, NULL, &why));
			cJSON_Delete(st);
		}
		g_free(why);
	}
	g_free(ip); g_free(code); g_free(matchId); g_free(camId);
}

void pt_match_remote_stop(const char* matchId) {
	g_mutex_lock(&matchLock);
	if (cur && !cur->over && matchId && strcmp(cur->spec.id, matchId) == 0) {
		g_free(cur->stoppedBy);
		cur->stoppedBy = g_strdup(cur->spec.camera);
		cur->stop = 1;
	}
	g_mutex_unlock(&matchLock);
}

/*------------------------------------------------------------ the page's view */
static cJSON* cells_json(GHashTable* t) {
	cJSON* o = cJSON_CreateObject();
	GHashTableIter it;
	gpointer k, v;
	g_hash_table_iter_init(&it, t);
	while (g_hash_table_iter_next(&it, &k, &v)) cJSON_AddStringToObject(o, k, v);
	return o;
}

cJSON* pt_match_state_since(long wireSince);
cJSON* pt_match_state(void) { return pt_match_state_since(0); }

cJSON* pt_match_state_since(long wireSince) {
	cJSON* o = cJSON_CreateObject();
	g_mutex_lock(&matchLock);
	Match* m = cur;
	if (!m) { g_mutex_unlock(&matchLock); cJSON_AddBoolToObject(o, "playing", 0); return o; }
	PtLive* l = &m->live;
	double elapsed = m->over ? (double)(m->endedAt - m->startedAt) : pt_live_elapsed(l);
	cJSON_AddBoolToObject(o, "playing", !m->over);
	cJSON_AddStringToObject(o, "id", m->spec.id);
	cJSON_AddStringToObject(o, "game", m->spec.game);
	cJSON_AddStringToObject(o, "camera", m->spec.camera);
	cJSON_AddBoolToObject(o, "host", m->spec.host);
	cJSON_AddBoolToObject(o, "encrypt", m->spec.encrypt);
	cJSON_AddNumberToObject(o, "minutes", m->spec.minutes);
	cJSON_AddStringToObject(o, "speed", m->spec.speed);
	/* where it is played: the host's game port, on the host's address (this camera's when hosting) */
	cJSON_AddStringToObject(o, "proto", strcmp(m->spec.game, "pong") == 0 ? "UDP" : "TCP");
	cJSON_AddNumberToObject(o, "port", m->peerPort);
	cJSON_AddStringToObject(o, "ip", m->peerIp ? m->peerIp : "");
	cJSON_AddNumberToObject(o, "elapsed", floor(elapsed));
	cJSON_AddNumberToObject(o, "left", fmax(0, m->spec.minutes * 60 - floor(elapsed)));
	cJSON_AddNumberToObject(o, "startedAt", (double)m->startedAt);
	if (m->over) {
		cJSON_AddStringToObject(o, "ended", m->endMessage ? m->endMessage : "");
		cJSON_AddNumberToObject(o, "winner", m->winner);
		cJSON_AddNumberToObject(o, "endedAt", (double)m->endedAt);
	}
	if (l->rtt > 0) cJSON_AddNumberToObject(o, "rttMs", round(l->rtt * 10) / 10);
	cJSON_AddBoolToObject(o, "trouble", l->trouble);
	if (strcmp(m->spec.game, "pong") == 0) {
		cJSON* p = cJSON_AddObjectToObject(o, "pong");
		cJSON_AddNumberToObject(p, "x", l->x); cJSON_AddNumberToObject(p, "y", l->y);
		/* speed and age let the page draw the ball between readings: where it is now, not where it was */
		cJSON_AddNumberToObject(p, "vx", round(l->vx * 10) / 10); cJSON_AddNumberToObject(p, "vy", round(l->vy * 10) / 10);
		cJSON_AddNumberToObject(p, "ageMs", l->pongAt ? round(pt_now_ms() - l->pongAt) : 0);
		cJSON_AddNumberToObject(p, "left", l->left); cJSON_AddNumberToObject(p, "right", l->right);
		cJSON_AddNumberToObject(p, "scoreLeft", l->sl); cJSON_AddNumberToObject(p, "scoreRight", l->sr);
		cJSON_AddNumberToObject(p, "lost10s", l->lost10s);
		cJSON_AddNumberToObject(p, "lostTotal", (double)l->lostTotal);
		cJSON_AddNumberToObject(p, "bytesOut", (double)l->bytesOut);
		cJSON_AddNumberToObject(p, "sent", (double)l->sent);
		cJSON_AddNumberToObject(p, "updateBytes", m->spec.encrypt ? 52 : 24);
	} else {
		cJSON* b = cJSON_AddObjectToObject(o, "battleship");
		cJSON* fleet = cJSON_AddArrayToObject(b, "fleet");
		for (guint i = 0; i < l->fleet->len; i++) cJSON_AddItemToArray(fleet, cJSON_CreateString(l->fleet->pdata[i]));
		cJSON_AddItemToObject(b, "atMe", cells_json(l->atMe));
		cJSON_AddItemToObject(b, "mine", cells_json(l->mine));
		if (l->lastAtMe) cJSON_AddStringToObject(b, "lastAtMe", l->lastAtMe);
		if (l->lastMine) cJSON_AddStringToObject(b, "lastMine", l->lastMine);
		cJSON_AddNumberToObject(b, "myLeft", l->myLeft);
		cJSON_AddNumberToObject(b, "theirLeft", l->theirLeft);
		cJSON_AddNumberToObject(b, "bytes", (double)l->wireBytes);
		cJSON* wire = cJSON_AddArrayToObject(b, "wire");
		for (int i = 0; i < l->wireN; i++) {
			int k = (l->wireHead + i) % MAX_WIRE;
			if (l->wire[k].seq <= wireSince) continue;
			cJSON* w = cJSON_CreateObject();
			cJSON_AddNumberToObject(w, "seq", (double)l->wire[k].seq);
			cJSON_AddNumberToObject(w, "t", round(l->wire[k].t * 10) / 10);
			cJSON_AddBoolToObject(w, "me", l->wire[k].me);
			cJSON_AddStringToObject(w, "text", l->wire[k].text);
			cJSON_AddNumberToObject(w, "bytes", l->wire[k].bytes);
			cJSON_AddItemToArray(wire, w);
		}
		cJSON_AddNumberToObject(b, "wireSeq", (double)l->wireSeq);
	}
	g_mutex_unlock(&matchLock);
	return o;
}

/*------------------------------------------------------------ link trouble, once a second on the main loop */
static gboolean trouble_tick(gpointer data) {
	(void)data;
	PtSettings s;
	pt_settings(&s);
	gboolean on = FALSE;
	gchar* camera = NULL;
	gchar* game = NULL;
	double rtt = -1;
	int lost = 0;
	g_mutex_lock(&matchLock);
	if (cur && !cur->over) {
		PtLive* l = &cur->live;
		double now = pt_now_ms();
		double lossPct = strcmp(cur->spec.game, "pong") == 0 ? 100.0 * l->lost10s / 300.0 : 0;
		gboolean over = (l->rtt > s.troubleRttMs) || lossPct > s.troubleLossPct;
		if (over) { l->underSince = 0; if (!l->overSince) l->overSince = now; }
		else { l->overSince = 0; if (!l->underSince) l->underSince = now; }
		if (!l->trouble && l->overSince && now - l->overSince >= 10000) l->trouble = TRUE;
		if (l->trouble && l->underSince && now - l->underSince >= 10000) l->trouble = FALSE;
		on = l->trouble;
		camera = g_strdup(cur->spec.camera);
		game = g_strdup(cur->spec.game);
		rtt = l->rtt;
		lost = l->lost10s;
	}
	g_mutex_unlock(&matchLock);
	if (!camera) {
		GString* names = g_string_new("");
		pt_peers_trouble(names);
		if (names->len) { on = TRUE; camera = g_strdup(names->str); }
		g_string_free(names, TRUE);
	}
	if (on != troubleSent || (on && g_strcmp0(camera, troubleCamera) != 0)) {
		pt_event_trouble(on, camera ? camera : "", game ? game : "", rtt, lost);
		if (on != troubleSent) kit_log(camera ? camera : "Link", on ? "Link trouble" : "Link trouble over",
		                               on ? (game ? "round trip or loss over the limit for 10 s" : "not answering (3 hellos)") : "", NULL);
		troubleSent = on;
		g_free(troubleCamera);
		troubleCamera = g_strdup(camera);
	}
	g_free(camera); g_free(game);
	return G_SOURCE_CONTINUE;
}

/*------------------------------------------------------------ metrics for Resource Monitor */
cJSON* pt_metrics_json(void) {
	cJSON* o = cJSON_CreateObject();
	cJSON* links = cJSON_AddArrayToObject(o, "links");
	cJSON* cams = pt_cameras_json(TRUE);
	cJSON* res = pt_results_json();
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	cJSON* c;
	cJSON_ArrayForEach(c, cams) {
		if (!cJSON_IsTrue(cJSON_GetObjectItem(c, "enabled"))) continue;
		const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(c, "name"));
		cJSON* l = cJSON_CreateObject();
		cJSON_AddStringToObject(l, "camera", name);
		cJSON_AddStringToObject(l, "address", cJSON_GetStringValue(cJSON_GetObjectItem(c, "address")));
		cJSON_AddStringToObject(l, "state", cJSON_GetStringValue(cJSON_GetObjectItem(c, "state")));
		cJSON* hr = cJSON_GetObjectItem(c, "rttMs");
		double rtt = hr ? hr->valuedouble : -1, p95 = -1, lostPct = -1;
		gboolean playing = FALSE;
		const char* game = NULL;
		g_mutex_lock(&matchLock);
		if (cur && !cur->over && strcmp(cur->spec.camera, name) == 0) {
			playing = TRUE;
			game = cur->spec.game;
			if (cur->live.rtt > 0) rtt = cur->live.rtt;
			p95 = rtt_p95(&cur->live);
			if (!strcmp(cur->spec.game, "pong")) lostPct = 100.0 * cur->live.lost10s / 300.0;
		}
		int ref = GPOINTER_TO_INT(g_hash_table_lookup(refused, name));
		if (playing) cJSON_AddStringToObject(l, "game", game);
		g_mutex_unlock(&matchLock);
		if (p95 < 0 || lostPct < 0) {
			cJSON* r;
			cJSON_ArrayForEach(r, res) {
				/* the newest match with that camera (port checks carry no game) */
				if (g_strcmp0(cJSON_GetStringValue(cJSON_GetObjectItem(r, "camera")), name) != 0 || !cJSON_GetObjectItem(r, "game")) continue;
				if (p95 < 0 && cJSON_GetObjectItem(r, "rttP95Ms")) p95 = cJSON_GetNumberValue(cJSON_GetObjectItem(r, "rttP95Ms"));
				if (lostPct < 0 && cJSON_GetObjectItem(r, "lostPct")) lostPct = cJSON_GetNumberValue(cJSON_GetObjectItem(r, "lostPct"));
				if (p95 >= 0 && lostPct >= 0) break;   /* loss comes from the newest Pong match, round trip from the newest match */
			}
		}
		if (rtt >= 0) cJSON_AddNumberToObject(l, "rttMs", round(rtt * 10) / 10);
		if (p95 >= 0) cJSON_AddNumberToObject(l, "rttP95Ms", round(p95 * 10) / 10);
		if (lostPct >= 0) cJSON_AddNumberToObject(l, "lostPct", round(lostPct * 10) / 10);
		cJSON_AddNumberToObject(l, "refused", ref);
		cJSON_AddBoolToObject(l, "playing", playing);
		cJSON_AddItemToArray(links, l);
	}
	cJSON* matches = cJSON_AddArrayToObject(o, "matches");
	cJSON* r;
	cJSON_ArrayForEach(r, res) {
		double end = cJSON_GetNumberValue(cJSON_GetObjectItem(r, "end"));
		const char* game = cJSON_GetStringValue(cJSON_GetObjectItem(r, "game"));
		if (!game || end < now - 86400) continue;
		cJSON* m = cJSON_CreateObject();
		cJSON_AddNumberToObject(m, "start", cJSON_GetNumberValue(cJSON_GetObjectItem(r, "at")));
		cJSON_AddNumberToObject(m, "end", end);
		cJSON_AddStringToObject(m, "game", game);
		cJSON_AddStringToObject(m, "camera", cJSON_GetStringValue(cJSON_GetObjectItem(r, "camera")));
		cJSON_AddItemToArray(matches, m);
	}
	g_mutex_lock(&matchLock);
	if (cur && !cur->over) {
		cJSON* m = cJSON_CreateObject();
		cJSON_AddNumberToObject(m, "start", (double)cur->startedAt);
		cJSON_AddNullToObject(m, "end");
		cJSON_AddStringToObject(m, "game", cur->spec.game);
		cJSON_AddStringToObject(m, "camera", cur->spec.camera);
		cJSON_AddItemToArray(matches, m);
	}
	g_mutex_unlock(&matchLock);
	cJSON_Delete(cams); cJSON_Delete(res);
	return o;
}

static void prom_label(GString* s, const char* v) {
	for (; v && *v; v++) {
		if (*v == '"' || *v == '\\') g_string_append_c(s, '\\');
		if (*v == '\n') { g_string_append(s, "\\n"); continue; }
		g_string_append_c(s, *v);
	}
}

gchar* pt_metrics_prom(void) {
	cJSON* o = pt_metrics_json();
	GString* s = g_string_new("");
	static const struct { const char* key; const char* name; const char* help; } M[] = {
		{ "rttMs", "port_testing_rtt_ms", "Last round trip to the other camera, in ms" },
		{ "rttP95Ms", "port_testing_rtt_p95_ms", "95th percentile round trip in the current or last match, in ms" },
		{ "lostPct", "port_testing_lost_percent", "Pong updates lost in the last 10 s, or in the last match, in percent" },
		{ "refused", "port_testing_refused_total", "Matches that could not start or broke off since the app started" } };
	cJSON* links = cJSON_GetObjectItem(o, "links");
	for (size_t i = 0; i < G_N_ELEMENTS(M); i++) {
		g_string_append_printf(s, "# HELP %s %s\n# TYPE %s %s\n", M[i].name, M[i].help, M[i].name, strcmp(M[i].key, "refused") ? "gauge" : "counter");
		cJSON* l;
		cJSON_ArrayForEach(l, links) {
			cJSON* v = cJSON_GetObjectItem(l, M[i].key);
			if (!cJSON_IsNumber(v)) continue;
			g_string_append_printf(s, "%s{camera=\"", M[i].name);
			prom_label(s, cJSON_GetStringValue(cJSON_GetObjectItem(l, "camera")));
			g_string_append_printf(s, "\"} %g\n", v->valuedouble);
		}
	}
	g_string_append(s, "# HELP port_testing_playing 1 while a match is playing with that camera\n# TYPE port_testing_playing gauge\n");
	cJSON* l;
	cJSON_ArrayForEach(l, links) {
		g_string_append(s, "port_testing_playing{camera=\"");
		prom_label(s, cJSON_GetStringValue(cJSON_GetObjectItem(l, "camera")));
		g_string_append_printf(s, "\"} %d\n", cJSON_IsTrue(cJSON_GetObjectItem(l, "playing")) ? 1 : 0);
	}
	cJSON_Delete(o);
	return g_string_free(s, FALSE);
}

static gboolean refused_reset(gpointer data) {
	(void)data;
	g_mutex_lock(&matchLock);
	g_hash_table_remove_all(refused);
	g_mutex_unlock(&matchLock);
	return G_SOURCE_CONTINUE;
}

void pt_match_init(void) {
	g_mutex_init(&matchLock);
	refused = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	gchar* path = data_path("results.json");
	gchar* text = NULL;
	if (g_file_get_contents(path, &text, NULL, NULL)) results = cJSON_Parse(text);
	if (!cJSON_IsArray(results)) { cJSON_Delete(results); results = cJSON_CreateArray(); }
	g_free(text); g_free(path);
	g_timeout_add_seconds(1, trouble_tick, NULL);
	g_timeout_add_seconds(86400, refused_reset, NULL);
}
