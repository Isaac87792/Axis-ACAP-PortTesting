/*
 * events.c: the camera events Port Testing sends, for Data Bender, rules and video management systems.
 * Each is a stateful event like AXIS Object Analytics' ("active" is its only state) with data fields:
 *   MatchPlaying  on while a match plays          camera, game
 *   LinkTrouble   on while the link is in trouble  camera, game, rtt_ms, lost
 *                 (round trip or loss over the Settings limits for 10 s in a match, or an enabled camera
 *                 that stopped answering, 3 hellos in a row)
 *   MatchWon      on for 2 s when this camera wins camera, game, score
 * Sending happens on the main loop: callers on other threads hand it over with g_idle_add.
 */
#include <string.h>
#include <syslog.h>
#include <axsdk/axevent.h>
#include "pt.h"

typedef struct { const char* id; const char* nice; guint decl; gboolean ready; gboolean state; } Ev;
static Ev EVENTS[] = {
	{ "MatchPlaying", "Match playing", 0, FALSE, FALSE },
	{ "LinkTrouble", "Link trouble", 0, FALSE, FALSE },
	{ "MatchWon", "Match won", 0, FALSE, FALSE } };
enum { E_PLAYING, E_TROUBLE, E_WON };

static AXEventHandler* handler = NULL;

static const char* FIELDS[] = { "camera", "game", "rtt_ms", "lost", "score" };

static void declared(guint decl, gpointer data) {
	Ev* e = data;
	(void)decl;
	e->ready = TRUE;
}

static void declare(Ev* e) {
	AXEventKeyValueSet* set = ax_event_key_value_set_new();
	gboolean off = FALSE;
	ax_event_key_value_set_add_key_value(set, "topic0", "tnsaxis", "CameraApplicationPlatform", AX_VALUE_TYPE_STRING, NULL);
	ax_event_key_value_set_add_key_value(set, "topic1", "tnsaxis", APP_PACKAGE, AX_VALUE_TYPE_STRING, NULL);
	ax_event_key_value_set_add_nice_names(set, "topic1", "tnsaxis", APP_PACKAGE, APP_NAME, NULL);
	ax_event_key_value_set_add_key_value(set, "topic2", "tnsaxis", e->id, AX_VALUE_TYPE_STRING, NULL);
	ax_event_key_value_set_add_nice_names(set, "topic2", "tnsaxis", e->id, e->nice, NULL);
	ax_event_key_value_set_add_key_value(set, "active", NULL, &off, AX_VALUE_TYPE_BOOL, NULL);
	ax_event_key_value_set_mark_as_data(set, "active", NULL, NULL);
	for (size_t i = 0; i < G_N_ELEMENTS(FIELDS); i++) {
		ax_event_key_value_set_add_key_value(set, FIELDS[i], NULL, "", AX_VALUE_TYPE_STRING, NULL);
		ax_event_key_value_set_mark_as_data(set, FIELDS[i], NULL, NULL);
	}
	GError* err = NULL;
	if (!ax_event_handler_declare2(handler, set, FALSE, (gchar*)"active", &e->decl, declared, e, &err)) {
		syslog(LOG_WARNING, "Could not declare the %s event: %s", e->id, err ? err->message : "unknown");
		if (err) g_error_free(err);
	}
	ax_event_key_value_set_free(set);
}

typedef struct { int which; gboolean on; gchar* v[5]; } Send;

static gboolean send_now(gpointer data) {
	Send* s = data;
	Ev* e = &EVENTS[s->which];
	if (handler && e->decl) {
		AXEventKeyValueSet* set = ax_event_key_value_set_new();
		gboolean on = s->on;
		ax_event_key_value_set_add_key_value(set, "active", NULL, &on, AX_VALUE_TYPE_BOOL, NULL);
		for (size_t i = 0; i < G_N_ELEMENTS(FIELDS); i++)
			ax_event_key_value_set_add_key_value(set, FIELDS[i], NULL, s->v[i] ? s->v[i] : "", AX_VALUE_TYPE_STRING, NULL);
		AXEvent* ev = ax_event_new2(set, NULL);
		GError* err = NULL;
		if (!ax_event_handler_send_event(handler, e->decl, ev, &err)) {
			syslog(LOG_WARNING, "Could not send the %s event: %s", e->id, err ? err->message : "unknown");
			if (err) g_error_free(err);
		} else e->state = on;
		ax_event_free(ev);
		ax_event_key_value_set_free(set);
	}
	for (int i = 0; i < 5; i++) g_free(s->v[i]);
	g_free(s);
	return G_SOURCE_REMOVE;
}

static void queue(int which, gboolean on, const char* camera, const char* game, double rtt, int lost, const char* score) {
	Send* s = g_new0(Send, 1);
	s->which = which;
	s->on = on;
	s->v[0] = g_strdup(camera);
	s->v[1] = g_strdup(game);
	s->v[2] = rtt >= 0 ? g_strdup_printf("%.1f", rtt) : g_strdup("");
	s->v[3] = lost >= 0 ? g_strdup_printf("%d", lost) : g_strdup("");
	s->v[4] = g_strdup(score);
	g_main_context_invoke(NULL, send_now, s);
}

void pt_event_playing(gboolean on, const char* camera, const char* game) { queue(E_PLAYING, on, camera, game, -1, -1, NULL); }

void pt_event_trouble(gboolean on, const char* camera, const char* game, double rttMs, int lost) { queue(E_TROUBLE, on, camera, game, rttMs, lost, NULL); }

static gboolean won_off(gpointer data) {
	(void)data;
	queue(E_WON, FALSE, "", "", -1, -1, "");
	return G_SOURCE_REMOVE;
}

static gboolean won_timer(gpointer data) {
	(void)data;
	g_timeout_add_seconds(2, won_off, NULL);
	return G_SOURCE_REMOVE;
}

void pt_event_won(const char* camera, const char* game, const char* score) {
	queue(E_WON, TRUE, camera, game, -1, -1, score);
	g_main_context_invoke(NULL, won_timer, NULL);
}

void pt_events_init(void) {
	handler = ax_event_handler_new();
	for (size_t i = 0; i < G_N_ELEMENTS(EVENTS); i++) declare(&EVENTS[i]);
}
