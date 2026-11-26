/*
 * battleship.c: Battleship between two cameras over one TCP connection. Each shot and its answer are
 * one short line of text, so with Encrypt off a capture reads every move:
 *   SHOT C5        a shot at C5
 *   C5 MISS        the answer: MISS, HIT, SUNK <ship> or WIN (the last ship sunk)
 * With Encrypt on, each line goes as "E <base64 of the AES-256-GCM sealed line>".
 * The cameras take turns; the one that joined fires first. The match ends when a fleet is sunk or the
 * time is up.
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/socket.h>
#include "pt.h"

static const struct { const char* name; int size; } FLEET[] = {
	{ "Carrier", 5 }, { "Battleship", 4 }, { "Cruiser", 3 }, { "Submarine", 3 }, { "Destroyer", 2 } };
#define SHIPS 5
static const char ROWS[] = "ABCDEFGHIJ";

typedef struct {
	int8_t ship[10][10];    /* -1 water, else the ship's index */
	int hits[SHIPS];
	int left;
} Board;

typedef struct {
	gboolean tried[10][10];
	int targets[64][2];
	int nTargets;
} Gunner;

static void cell_name(int r, int c, char out[8]) {
	out[0] = ROWS[r];
	if (c == 9) { out[1] = '1'; out[2] = '0'; out[3] = 0; }
	else { out[1] = (char)('1' + c); out[2] = 0; }
}

static gboolean parse_cell(const char* s, int* r, int* c) {
	if (!s || s[0] < 'A' || s[0] > 'J') return FALSE;
	int col = atoi(s + 1);
	if (col < 1 || col > 10) return FALSE;
	*r = s[0] - 'A';
	*c = col - 1;
	return TRUE;
}

/* The fleet at random, no two ships touching end to end or side by side */
static void place(Board* b) {
	memset(b->ship, -1, sizeof(b->ship));
	memset(b->hits, 0, sizeof(b->hits));
	b->left = 0;
	for (int i = 0; i < SHIPS; i++) {
		for (;;) {
			gboolean down = g_random_boolean();
			int r = g_random_int_range(0, 10), c = g_random_int_range(0, 10), n = FLEET[i].size;
			if ((down && r + n > 10) || (!down && c + n > 10)) continue;
			gboolean free = TRUE;
			for (int k = 0; k < n && free; k++) {
				int rr = down ? r + k : r, cc = down ? c : c + k;
				for (int dr = -1; dr <= 1; dr++)
					for (int dc = -1; dc <= 1; dc++)
						if (rr + dr >= 0 && rr + dr < 10 && cc + dc >= 0 && cc + dc < 10 && b->ship[rr + dr][cc + dc] >= 0) free = FALSE;
			}
			if (!free) continue;
			for (int k = 0; k < n; k++) b->ship[down ? r + k : r][down ? c : c + k] = (int8_t)i;
			b->left += n;
			break;
		}
	}
}

static const char* answer(Board* b, int r, int c, char out[32]) {
	int s = b->ship[r][c];
	if (s < 0) return "MISS";
	b->ship[r][c] = -1;
	b->left--;
	if (++b->hits[s] < FLEET[s].size) return "HIT";
	if (b->left == 0) return "WIN";
	snprintf(out, 32, "SUNK %s", FLEET[s].name);
	return out;
}

/* Where to fire: at random, but next to a hit until its ship is sunk (as a person would) */
static void next_shot(Gunner* g, int* r, int* c) {
	while (g->nTargets > 0) {
		int tr = g->targets[0][0], tc = g->targets[0][1];
		memmove(g->targets, g->targets + 1, sizeof(g->targets[0]) * (size_t)(--g->nTargets));
		if (!g->tried[tr][tc]) { g->tried[tr][tc] = TRUE; *r = tr; *c = tc; return; }
	}
	for (;;) {
		int tr = g_random_int_range(0, 10), tc = g_random_int_range(0, 10);
		if (!g->tried[tr][tc]) { g->tried[tr][tc] = TRUE; *r = tr; *c = tc; return; }
	}
}

static void heard(Gunner* g, int r, int c, const char* result) {
	if (strncmp(result, "SUNK", 4) == 0) { g->nTargets = 0; return; }
	if (strcmp(result, "HIT") != 0) return;
	static const int steps[4][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 } };
	for (int i = 0; i < 4; i++) {
		int rr = r + steps[i][0], cc = c + steps[i][1];
		if (rr >= 0 && rr < 10 && cc >= 0 && cc < 10 && g->nTargets < 64) { g->targets[g->nTargets][0] = rr; g->targets[g->nTargets][1] = cc; g->nTargets++; }
	}
}

typedef struct {
	PtMatchSpec* m;
	int fd;
	PtLive* live;
	char buf[2048];
	size_t have;
} Conn;

static int send_line(Conn* k, const char* text) {
	int rc;
	int bytes;
	if (k->m->encrypt) {
		uint8_t sealed[256];
		int n = pt_seal(k->m->key, (const uint8_t*)text, (int)strlen(text), sealed, sizeof(sealed));
		if (n < 0) return -1;
		gchar* b64 = g_base64_encode(sealed, n);
		gchar* line = g_strconcat("E ", b64, NULL);
		rc = pt_line_write(k->fd, line);
		bytes = (int)strlen(line) + 1;
		g_free(b64); g_free(line);
	} else {
		rc = pt_line_write(k->fd, text);
		bytes = (int)strlen(text) + 1;
	}
	if (rc == 0) pt_live_wire(k->live, TRUE, text, bytes);
	return rc;
}

/* One line within the wait, as plain text (opened when sealed); NULL on time out, close or a bad seal.
 * *closed says the other side went away. */
static gchar* read_line(Conn* k, int waitMs, gboolean* closed) {
	*closed = FALSE;
	gchar* raw = pt_line_read(k->fd, waitMs, k->buf, sizeof(k->buf), &k->have);
	if (!raw) {
		/* tell a quiet wait from a closed connection */
		char peek;
		ssize_t r = recv(k->fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
		if (r == 0) *closed = TRUE;
		return NULL;
	}
	int bytes = (int)strlen(raw) + 1;
	gchar* text = raw;
	if (k->m->encrypt) {
		text = NULL;
		if (strncmp(raw, "E ", 2) == 0) {
			gsize n = 0;
			guchar* sealed = g_base64_decode(raw + 2, &n);
			uint8_t plain[256];
			int len = sealed ? pt_open(k->m->key, sealed, (int)n, plain, sizeof(plain) - 1) : -1;
			if (len >= 0) { plain[len] = 0; text = g_strdup((char*)plain); }
			g_free(sealed);
		}
		g_free(raw);
		if (!text) { *closed = TRUE; return NULL; }
	}
	pt_live_wire(k->live, FALSE, text, bytes);
	return text;
}

int pt_play_battleship(PtMatchSpec* m, int fd, PtLive* live, volatile int* stop, gchar** why) {
	Board mine;
	place(&mine);
	const char* cells[17];
	char names[17][8];
	int nc = 0;
	for (int r = 0; r < 10; r++)
		for (int c = 0; c < 10; c++)
			if (mine.ship[r][c] >= 0 && nc < 17) { cell_name(r, c, names[nc]); cells[nc] = names[nc]; nc++; }
	pt_live_fleet(live, cells, nc);

	Gunner gun = { 0 };
	Conn k = { m, fd, live, { 0 }, 0 };
	int pause = !m->speed || strcmp(m->speed, "normal") == 0 ? 1000 : strcmp(m->speed, "slow") == 0 ? 2000 : 300;
	gboolean myTurn = !m->host;   /* the camera that joined fires first */
	double quietSince = pt_now_ms();

	while (!*stop) {
		if (pt_live_elapsed(live) >= m->minutes * 60.0) return 0;
		if (myTurn) {
			for (int waited = 0; waited < pause && !*stop; waited += 50) g_usleep(50000);
			if (*stop) break;
			int r, c;
			next_shot(&gun, &r, &c);
			char cell[8];
			cell_name(r, c, cell);
			gchar* shot = g_strconcat("SHOT ", cell, NULL);
			double t0 = pt_now_ms();
			int rc = send_line(&k, shot);
			g_free(shot);
			if (rc != 0) { *why = g_strdup_printf("The connection to %s closed", m->camera); return 0; }
			gboolean closed = FALSE;
			gchar* reply = NULL;
			while (!reply && !*stop && pt_now_ms() - t0 < 15000) {
				reply = read_line(&k, 500, &closed);
				if (closed) break;
			}
			if (!reply) {
				if (*stop) break;
				*why = g_strdup_printf(closed ? "The connection to %s closed" : "%s didn't answer a shot in 15 s", m->camera);
				return 0;
			}
			pt_live_battleship_rtt(live, pt_now_ms() - t0);
			const char* result = reply;
			if (g_str_has_prefix(reply, cell) && reply[strlen(cell)] == ' ') result = reply + strlen(cell) + 1;
			heard(&gun, r, c, result);
			pt_live_shot(live, TRUE, cell, result);
			gboolean won = strcmp(result, "WIN") == 0;
			g_free(reply);
			if (won) return 1;
		} else {
			gboolean closed = FALSE;
			gchar* shot = read_line(&k, 500, &closed);
			if (!shot) {
				if (closed) { *why = g_strdup_printf("The connection to %s closed", m->camera); return 0; }
				if (pt_now_ms() - quietSince > pause + 15000) { *why = g_strdup_printf("%s didn't fire in 15 s", m->camera); return 0; }
				continue;
			}
			quietSince = pt_now_ms();
			int r, c;
			if (!g_str_has_prefix(shot, "SHOT ") || !parse_cell(shot + 5, &r, &c)) {
				*why = g_strdup_printf("%s sent something that isn't a shot", m->camera);
				g_free(shot);
				return 0;
			}
			char cell[8], sunk[32];
			cell_name(r, c, cell);
			const char* result = answer(&mine, r, c, sunk);
			gchar* line = g_strdup_printf("%s %s", cell, result);
			int rc = send_line(&k, line);
			g_free(line);
			pt_live_shot(live, FALSE, cell, result);
			gboolean lost = strcmp(result, "WIN") == 0;
			g_free(shot);
			if (rc != 0) { *why = g_strdup_printf("The connection to %s closed", m->camera); return 0; }
			if (lost) return 2;
		}
		myTurn = !myTurn;
	}
	return 0;
}
