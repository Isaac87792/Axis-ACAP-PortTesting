/*
 * pong.c: Pong between two cameras over UDP, about 30 updates a second each way, each a 24-byte
 * datagram. A lost one shows as the ball skipping. The host runs the game (ball, score) and sends its
 * state; the camera that joined sends its paddle. Both move their paddles themselves, a little late and
 * a little off, as players do. First to 11 points, or the time is up.
 *
 * The datagrams (big-endian), 24 bytes:
 *   host: 'S', 0, sequence (2), ball x, ball y (2 each, 0-10000), left paddle, right paddle (2 each),
 *         left score, right score (1 each), sent at (8, unix microseconds; the joiner echoes it back to
 *         time the round trip), round trip the host measured (2, tenths of a ms)
 *   join: 'P', 0, sequence (2), right paddle (2), echo of the host's last "sent at" (8), 10 spare
 * With Encrypt on, each is sealed with AES-256-GCM under the match key (52 bytes on the wire).
 */
#include <string.h>
#include <math.h>
#include <errno.h>
#include <poll.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include "pt.h"

#define RATE      30
#define TO_WIN    11
#define COURT     10000.0
#define SPAN      1800.0
#define DLEN      24
#define SILENCE_S 10

typedef struct {
	double x, y, vx, vy, left, right;
	int sl, sr;
} State;

static double rnd(void) { return g_random_double(); }

static void serve(State* s, double toward) {
	s->x = s->y = COURT / 2;
	double a = (rnd() - 0.5) * 1.2;
	s->vx = toward * cos(a) * 160;
	s->vy = sin(a) * 160;
}

/* One update; TRUE when a point was scored */
static gboolean step(State* s) {
	s->x += s->vx;
	s->y += s->vy;
	if (s->y < 0 || s->y > COURT) { s->vy = -s->vy; s->y = fmax(0, fmin(COURT, s->y)); }
	if (s->x <= 300 && s->vx < 0) {
		/* a hit bounces off the paddle's face (x = 300), not wherever this update left the ball */
		if (fabs(s->y - s->left) <= SPAN / 2) { s->x = 300; s->vx = -s->vx * 1.04; s->vy += (s->y - s->left) / 12; }
		else if (s->x < 0) { s->sr++; serve(s, -1); return TRUE; }
	} else if (s->x >= COURT - 300 && s->vx > 0) {
		if (fabs(s->y - s->right) <= SPAN / 2) { s->x = COURT - 300; s->vx = -s->vx * 1.04; s->vy += (s->y - s->right) / 12; }
		else if (s->x > COURT) { s->sl++; serve(s, 1); return TRUE; }
	}
	s->vx = fmax(-420, fmin(420, s->vx));
	return FALSE;
}

static double follow(double paddle, double ballY, double aim) {
	double move = fmax(-130, fmin(130, ballY + aim - paddle));
	return fmax(SPAN / 2, fmin(COURT - SPAN / 2, paddle + move));
}

static uint16_t clamp16(double v) { return (uint16_t)fmax(0, fmin(COURT, v)); }
static void put16(uint8_t* p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xff; }
static uint16_t get16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put64(uint8_t* p, uint64_t v) { for (int i = 7; i >= 0; i--) { p[i] = v & 0xff; v >>= 8; } }
static uint64_t get64(const uint8_t* p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }

/* Gaps in the sequence numbers over the last 10 s */
typedef struct {
	uint16_t last;
	gboolean started;
	double at[600];
	int n;
	long total;
} Loss;

static void loss_arrived(Loss* l, uint16_t seq, double now) {
	if (l->started) {
		uint16_t gap = (uint16_t)(seq - l->last);
		if (gap == 0 || gap >= 1000) return;   /* a repeat, or one from before */
		for (uint16_t i = 1; i < gap; i++) {
			l->total++;
			if (l->n < 600) l->at[l->n++] = now;
		}
	}
	l->last = seq;
	l->started = TRUE;
}

static int loss_10s(Loss* l, double now) {
	int k = 0;
	for (int i = 0; i < l->n; i++) if (now - l->at[i] <= 10000) l->at[k++] = l->at[i];
	l->n = k;
	return k;
}

static gboolean same_ip(const struct sockaddr_storage* a, const char* ip) {
	char t[INET6_ADDRSTRLEN] = "";
	if (a->ss_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in*)a)->sin_addr, t, sizeof(t));
	else if (a->ss_family == AF_INET6) {
		const struct sockaddr_in6* s6 = (const struct sockaddr_in6*)a;
		if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) inet_ntop(AF_INET, &s6->sin6_addr.s6_addr[12], t, sizeof(t));
		else inet_ntop(AF_INET6, &s6->sin6_addr, t, sizeof(t));
	}
	return strcmp(t, ip) == 0;
}

int pt_play_pong(PtMatchSpec* m, int fd, const char* peerIp, int peerPort, PtLive* live, volatile int* stop, gchar** why) {
	gboolean host = m->host;
	State s = { 0 };
	s.left = s.right = COURT / 2;
	serve(&s, 1);
	Loss loss = { 0 };
	double myPaddle = COURT / 2, aim = (rnd() - 0.5) * 2400;
	double rtt = 0;
	uint64_t lastEcho = 0;
	long bytesOut = 0, sent = 0;
	uint16_t seq = 0;
	/* joiner: the ball's speed, worked out from the host's last two updates */
	double jvx = 0, jvy = 0, px = -1, py = 0;
	uint16_t pseq = 0;
	gboolean heard = FALSE;
	double lastHeard = pt_now_ms();
	double started = pt_now_ms();
	/* where datagrams go: the joiner knows the host's address and port; the host answers the joiner
	 * at the port its datagrams come from, but only from the joiner's address */
	struct sockaddr_storage to = { 0 };
	socklen_t toLen = 0;
	if (!host) {
		struct sockaddr_in* t4 = (struct sockaddr_in*)&to;
		struct sockaddr_in6* t6 = (struct sockaddr_in6*)&to;
		if (inet_pton(AF_INET, peerIp, &t4->sin_addr) == 1) { t4->sin_family = AF_INET; t4->sin_port = htons(peerPort); toLen = sizeof(*t4); }
		else if (inet_pton(AF_INET6, peerIp, &t6->sin6_addr) == 1) { t6->sin6_family = AF_INET6; t6->sin6_port = htons(peerPort); toLen = sizeof(*t6); }
		else { *why = g_strdup("The other camera's address can't be used"); return 0; }
	}
	double nextTick = pt_now_ms(), nextShow = pt_now_ms();
	int finalLeft = -1;   /* host: datagrams still to send after the last point */
	int winner = 0;

	while (!*stop) {
		double now = pt_now_ms();
		if (pt_live_elapsed(live) >= m->minutes * 60.0) return 0;   /* time's up */
		if (now - lastHeard > (heard ? SILENCE_S : 15) * 1000.0) {
			*why = g_strdup_printf(heard ? "Nothing came from %s for %d s" : "%s never answered on UDP (no datagram in %d s)", m->camera, heard ? SILENCE_S : 15);
			return 0;
		}
		int wait = (int)fmax(0, fmin(nextTick, nextShow) - now);
		struct pollfd p = { fd, POLLIN, 0 };
		int rc = poll(&p, 1, wait > 100 ? 100 : wait);
		if (rc > 0) {
			uint8_t buf[256], plain[64];
			struct sockaddr_storage from;
			socklen_t fl = sizeof(from);
			ssize_t r = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr*)&from, &fl);
			if (r > 0 && same_ip(&from, peerIp)) {
				const uint8_t* d = buf;
				int len = (int)r;
				if (m->encrypt) { len = pt_open(m->key, buf, (int)r, plain, sizeof(plain)); d = plain; }
				if (len >= DLEN) {
					double t = pt_now_ms();
					loss_arrived(&loss, get16(d + 2), t);
					heard = TRUE;
					lastHeard = t;
					if (host && d[0] == 'P') {
						s.right = get16(d + 4);
						uint64_t echo = get64(d + 6);
						if (echo) rtt = (g_get_real_time() - (gint64)echo) / 1000.0;
						if (!toLen || memcmp(&to, &from, fl) != 0) { memcpy(&to, &from, fl); toLen = fl; }
					} else if (!host && d[0] == 'S') {
						s.x = get16(d + 4); s.y = get16(d + 6);
						uint16_t sq = get16(d + 2), gap = (uint16_t)(sq - pseq);
						if (px >= 0 && gap > 0 && gap < 10 && fabs(s.x - px) / gap <= 450) { jvx = (s.x - px) / gap; jvy = (s.y - py) / gap; }
						if (gap > 0 && gap < 1000) { px = s.x; py = s.y; pseq = sq; } else if (px < 0) { px = s.x; py = s.y; pseq = sq; }
						s.left = get16(d + 8);
						s.sl = d[12]; s.sr = d[13];
						lastEcho = get64(d + 14);
						rtt = get16(d + 22) / 10.0;
						if (s.sl >= TO_WIN || s.sr >= TO_WIN) winner = s.sr > s.sl ? 1 : 2;
					}
				}
			}
		}
		now = pt_now_ms();
		if (now >= nextShow) {
			nextShow = now + 1000.0 / RATE;   /* every update, so the page draws from fresh numbers */
			pt_live_pong(live, (int)s.x, (int)s.y, host ? s.vx : jvx, host ? s.vy : jvy, (int)s.left, (int)(host ? s.right : myPaddle), s.sl, s.sr, rtt, loss_10s(&loss, now), bytesOut, sent, loss.total);
			if (winner) return winner;
		}
		if (now < nextTick) continue;
		nextTick += 1000.0 / RATE;
		if (nextTick < now) nextTick = now + 1000.0 / RATE;   /* fell behind: don't catch up in a burst */

		uint8_t d[DLEN] = { 0 };
		put16(d + 2, ++seq);
		if (host) {
			myPaddle = follow(myPaddle, s.y, aim);
			s.left = myPaddle;
			if (finalLeft < 0 && step(&s)) aim = (rnd() - 0.5) * 2400;
			d[0] = 'S';
			put16(d + 4, clamp16(s.x)); put16(d + 6, clamp16(s.y));
			put16(d + 8, clamp16(s.left)); put16(d + 10, clamp16(s.right));
			d[12] = (uint8_t)s.sl; d[13] = (uint8_t)s.sr;
			put64(d + 14, (uint64_t)g_get_real_time());
			put16(d + 22, (uint16_t)fmin(65535, rtt * 10));
			if (finalLeft < 0 && (s.sl >= TO_WIN || s.sr >= TO_WIN)) finalLeft = 5;   /* a few more so the joiner sees the final score */
		} else {
			myPaddle = follow(myPaddle, s.y, aim);
			d[0] = 'P';
			put16(d + 4, clamp16(myPaddle));
			put64(d + 6, lastEcho);
		}
		if (!toLen) continue;   /* the host waits to hear from the joiner first */
		uint8_t sealed[128];
		const uint8_t* out = d;
		int outLen = DLEN;
		if (m->encrypt) { outLen = pt_seal(m->key, d, DLEN, sealed, sizeof(sealed)); out = sealed; }
		if (outLen > 0 && sendto(fd, out, outLen, 0, (struct sockaddr*)&to, toLen) == outLen) { bytesOut += outLen; sent++; }
		if (finalLeft > 0 && --finalLeft == 0) {
			pt_live_pong(live, (int)s.x, (int)s.y, 0, 0, (int)s.left, (int)s.right, s.sl, s.sr, rtt, loss_10s(&loss, now), bytesOut, sent, loss.total);
			return s.sl > s.sr ? 1 : 2;
		}
		(void)started;
	}
	return 0;
}
