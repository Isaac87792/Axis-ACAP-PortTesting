/*
 * Port Testing: two cameras play Pong (UDP) and Battleship (TCP) against each other so their traffic
 * can be watched and measured, plus an instant port check. Built on the ACAP UI kit.
 *
 * Endpoints (manifest.json httpConfig):
 *   match     GET  ?wire=<seq>  the match playing now, or the last one (viewer)
 *             POST {"action":"start","camera","game","minutes","speed","encrypt"} | {"action":"stop"}
 *   start     POST {"camera","game":"pong"|"battleship"|"check","minutes","proto","port"} for other apps
 *                  (Data Bender); 409 while a match plays
 *   check     POST {"address","proto":"tcp"|"udp","port","repeat":bool}   the instant port check
 *   cameras   GET  the other cameras with their state (never the pair codes)
 *             POST {"cameras":[{id,name,address,enabled,pairCode?}]}  pairCode only when changed
 *   test      POST {"id"}  a signed hello to that camera now
 *   setup     GET/POST the settings below, checked before saving
 *   results   GET  the last 50 matches and repeated checks (viewer); POST {"action":"clear"}
 *   metrics   GET  round trip, loss and refusals per camera, matches of the last 24 h (viewer);
 *                  ?format=prom as Prometheus text
 *   plus the kit's resources, processes, apps, log and configio, and ACAP.c's app and settings.
 *
 * Every POST takes JSON only, so no form or link on another site can send it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <syslog.h>
#include <sys/resource.h>
#include <glib.h>
#include <glib-unix.h>
#include "ACAP.h"
#include "cJSON.h"
#include "kit.h"
#include "pt.h"

#define MEM_LIMIT_KB 32768   /* about ten times normal use; see kit_limits() in kit.h */

#define LOG(fmt, args...) { syslog(LOG_INFO, fmt, ## args); printf(fmt, ## args); }

static GMainLoop* main_loop = NULL;
static GMutex setLock;
static PtSettings current = { 5300, 5301, 5302, 5, 15, 50, 2.0 };

void pt_settings(PtSettings* out) {
	g_mutex_lock(&setLock);
	*out = current;
	g_mutex_unlock(&setLock);
}

static int clampi(cJSON* v, int lo, int hi, int def) {
	if (!cJSON_IsNumber(v)) return def;
	int n = (int)v->valuedouble;
	return n < lo ? lo : n > hi ? hi : n;
}

static void Settings_Updated(const char* service, cJSON* data) {
	g_mutex_lock(&setLock);
	if (!strcmp(service, "controlPort")) current.controlPort = clampi(data, 1024, 65535, 5300);
	else if (!strcmp(service, "battleshipPort")) current.battleshipPort = clampi(data, 1024, 65535, 5301);
	else if (!strcmp(service, "pongPort")) current.pongPort = clampi(data, 1024, 65535, 5302);
	else if (!strcmp(service, "longestMinutes")) current.longestMinutes = clampi(data, 1, CEILING_MINUTES, 15);
	else if (!strcmp(service, "defaultMinutes")) current.defaultMinutes = clampi(data, 1, CEILING_MINUTES, 5);
	else if (!strcmp(service, "troubleRttMs")) current.troubleRttMs = clampi(data, 1, 60000, 50);
	else if (!strcmp(service, "troubleLossPct")) current.troubleLossPct = cJSON_IsNumber(data) && data->valuedouble >= 0 && data->valuedouble <= 100 ? data->valuedouble : 2.0;
	if (current.defaultMinutes > current.longestMinutes) current.defaultMinutes = current.longestMinutes;
	g_mutex_unlock(&setLock);
	if (!strcmp(service, "networks") && cJSON_IsString(data)) pt_networks_set(data->valuestring);
}

/*---------------------------------------------------------------- helpers */
static cJSON* json_post(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	const char* method = ACAP_HTTP_Get_Method(request);
	const char* type = ACAP_HTTP_Get_Content_Type(request);
	if (!method || strcmp(method, "POST") != 0 || !type || !strstr(type, "application/json")) {
		ACAP_HTTP_Respond_Error(response, 405, "Use POST with JSON");
		return NULL;
	}
	const char* body = ACAP_HTTP_Get_Body(request);
	cJSON* in = body ? cJSON_ParseWithLength(body, ACAP_HTTP_Get_Body_Length(request)) : NULL;
	if (!cJSON_IsObject(in)) {
		cJSON_Delete(in);
		ACAP_HTTP_Respond_Error(response, 400, "The body is not a JSON object");
		return NULL;
	}
	return in;
}

static gboolean is_get(const ACAP_HTTP_Request request) {
	const char* m = ACAP_HTTP_Get_Method(request);
	return !m || strcmp(m, "GET") == 0;
}

static void respond_ok(ACAP_HTTP_Response response, const char* message) {
	cJSON* out = cJSON_CreateObject();
	cJSON_AddBoolToObject(out, "ok", 1);
	cJSON_AddStringToObject(out, "message", message ? message : "");
	ACAP_HTTP_Respond_JSON(response, out);
	cJSON_Delete(out);
}

static const char* str(cJSON* o, const char* key) { return cJSON_GetStringValue(cJSON_GetObjectItem(o, key)); }

static const char* who_of(const ACAP_HTTP_Request request) {
	const char* u = ACAP_HTTP_Get_User(request);
	return u && *u ? u : "Camera user";
}

/*---------------------------------------------------------------- match */
static void HTTP_match(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	if (is_get(request)) {
		char* w = ACAP_HTTP_Request_Param(request, "wire");
		long since = w ? atol(w) : 0;
		free(w);
		cJSON* s = pt_match_state_since(since);
		ACAP_HTTP_Respond_JSON(response, s);
		cJSON_Delete(s);
		return;
	}
	cJSON* in = json_post(response, request);
	if (!in) return;
	const char* action = str(in, "action");
	if (action && !strcmp(action, "stop")) {
		if (!pt_match_busy()) ACAP_HTTP_Respond_Error(response, 409, "No match is playing");
		else { pt_match_stop(who_of(request), TRUE); respond_ok(response, "Stopping the match"); }
	} else if (action && !strcmp(action, "start")) {
		int conflict = 0;
		gchar* why = pt_match_start(str(in, "camera"), str(in, "game"), (int)cJSON_GetNumberValue(cJSON_GetObjectItem(in, "minutes")),
		                            str(in, "speed"), cJSON_IsTrue(cJSON_GetObjectItem(in, "encrypt")), who_of(request), &conflict);
		if (why) ACAP_HTTP_Respond_Error(response, conflict ? 409 : 400, why);
		else respond_ok(response, "Match started");
		g_free(why);
	} else ACAP_HTTP_Respond_Error(response, 400, "action must be start or stop");
	cJSON_Delete(in);
}

/* For other apps on the camera (Data Bender): start a match or run a check */
static void HTTP_start(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	cJSON* in = json_post(response, request);
	if (!in) return;
	const char* game = str(in, "game");
	const char* who = ACAP_HTTP_Get_User(request);
	gchar* by = g_strdup_printf("%s (start endpoint)", who && *who ? who : "another app");
	if (game && !strcmp(game, "check")) {
		gchar *ip = NULL, *why = NULL;
		const char* cam = str(in, "camera");
		if (!pt_camera_lookup(cam, NULL, NULL, &ip, NULL, &why)) ACAP_HTTP_Respond_Error(response, 400, why);
		else {
			cJSON* r = pt_check_run(ip, str(in, "proto") ? str(in, "proto") : "tcp", (int)cJSON_GetNumberValue(cJSON_GetObjectItem(in, "port")), 0, by, &why);
			if (!r) ACAP_HTTP_Respond_Error(response, why && strstr(why, "already") ? 409 : 400, why ? why : "The check could not run");
			else {
				cJSON_AddBoolToObject(r, "ok", 1);
				cJSON_AddStringToObject(r, "message", str(r, "result"));
				ACAP_HTTP_Respond_JSON(response, r);
				cJSON_Delete(r);
			}
		}
		g_free(ip); g_free(why);
	} else {
		int conflict = 0;
		gchar* why = pt_match_start(str(in, "camera"), game, (int)cJSON_GetNumberValue(cJSON_GetObjectItem(in, "minutes")),
		                            str(in, "speed"), cJSON_IsTrue(cJSON_GetObjectItem(in, "encrypt")), by, &conflict);
		if (why) ACAP_HTTP_Respond_Error(response, conflict ? 409 : 400, why);
		else respond_ok(response, "Match started");
		g_free(why);
	}
	g_free(by);
	cJSON_Delete(in);
}

static void HTTP_check(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	cJSON* in = json_post(response, request);
	if (!in) return;
	gchar* why = NULL;
	cJSON* r = pt_check_run(str(in, "address"), str(in, "proto"), (int)cJSON_GetNumberValue(cJSON_GetObjectItem(in, "port")),
	                        cJSON_IsTrue(cJSON_GetObjectItem(in, "repeat")), who_of(request), &why);
	if (!r) ACAP_HTTP_Respond_Error(response, why && strstr(why, "already") ? 409 : 400, why ? why : "The check could not run");
	else { ACAP_HTTP_Respond_JSON(response, r); cJSON_Delete(r); }
	g_free(why);
	cJSON_Delete(in);
}

/*---------------------------------------------------------------- cameras */
static void HTTP_cameras(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	if (is_get(request)) {
		cJSON* out = cJSON_CreateObject();
		cJSON_AddItemToObject(out, "cameras", pt_cameras_json(TRUE));
		cJSON_AddBoolToObject(out, "busy", pt_match_busy());
		ACAP_HTTP_Respond_JSON(response, out);
		cJSON_Delete(out);
		return;
	}
	cJSON* in = json_post(response, request);
	if (!in) return;
	cJSON* list = cJSON_GetObjectItem(in, "cameras");
	gchar* why = pt_cameras_check(list, NULL);
	if (why) ACAP_HTTP_Respond_Error(response, 400, why);
	else if (!pt_cameras_apply(list)) ACAP_HTTP_Respond_Error(response, 500, "The cameras could not be saved");
	else {
		int codesSet = 0;
		cJSON* c;
		cJSON_ArrayForEach(c, list) if (str(c, "pairCode") && *str(c, "pairCode")) codesSet++;
		gchar* d = g_strdup_printf("%d camera(s)%s", cJSON_GetArraySize(list), codesSet ? ", pair code changed" : "");
		kit_log("Cameras", "Saved", d, who_of(request));
		g_free(d);
		respond_ok(response, "Saved");
	}
	g_free(why);
	cJSON_Delete(in);
}

static void HTTP_test(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	cJSON* in = json_post(response, request);
	if (!in) return;
	const char* id = str(in, "id");
	gchar* why = NULL;
	gchar* name = NULL;
	if (id) pt_camera_lookup(id, NULL, &name, NULL, NULL, &why);
	g_free(why); why = NULL;
	double rtt = id ? pt_peers_hello_sync(id, &why) : -1;
	cJSON* out = cJSON_CreateObject();
	cJSON_AddBoolToObject(out, "ok", rtt >= 0);
	gchar* msg = rtt >= 0 ? g_strdup_printf("Answered in %.1f ms", rtt) : g_strdup(why ? why : "No saved camera with that id. Save first.");
	cJSON_AddStringToObject(out, "message", msg);
	if (rtt >= 0) cJSON_AddNumberToObject(out, "rttMs", rtt);
	ACAP_HTTP_Respond_JSON(response, out);
	kit_log(name ? name : "Camera", "Test", msg, who_of(request));
	g_free(name); g_free(msg); g_free(why);
	cJSON_Delete(out);
	cJSON_Delete(in);
}

/*---------------------------------------------------------------- settings */
static const char* const SETUP_KEYS[] = { "networks", "controlPort", "battleshipPort", "pongPort", "defaultMinutes", "longestMinutes", "troubleRttMs", "troubleLossPct", NULL };

static gchar* Setup_Check(cJSON* v, cJSON* notes) {
	if (!cJSON_IsObject(v)) return g_strdup("the settings must be an object.");
	cJSON* n = cJSON_GetObjectItem(v, "networks");
	if (n) {
		if (!cJSON_IsString(n)) return g_strdup("networks must be text such as 10.0.0.0/8, 192.168.0.0/16.");
		gchar* why = pt_networks_check(n->valuestring);
		if (why) { gchar* w = g_strdup_printf("Allowed networks: %s", why); g_free(why); return w; }
	}
	int ports[3] = { 0, 0, 0 };
	static const char* const P[] = { "controlPort", "battleshipPort", "pongPort" };
	PtSettings s;
	pt_settings(&s);
	int cur[3] = { s.controlPort, s.battleshipPort, s.pongPort };
	for (int i = 0; i < 3; i++) {
		cJSON* p = cJSON_GetObjectItem(v, P[i]);
		if (p && (!cJSON_IsNumber(p) || p->valuedouble < 1024 || p->valuedouble > 65535 || p->valuedouble != (int)p->valuedouble))
			return g_strdup("ports must be whole numbers from 1024 to 65535.");
		ports[i] = p ? (int)p->valuedouble : cur[i];
	}
	if (ports[0] == ports[1]) return g_strdup("the invite port and the Battleship port must differ (both are TCP).");
	cJSON* lo = cJSON_GetObjectItem(v, "defaultMinutes");
	cJSON* hi = cJSON_GetObjectItem(v, "longestMinutes");
	int d = lo ? (int)cJSON_GetNumberValue(lo) : s.defaultMinutes, l = hi ? (int)cJSON_GetNumberValue(hi) : s.longestMinutes;
	if (l < 1 || l > CEILING_MINUTES) return g_strdup_printf("the longest match must be 1 to %d minutes.", CEILING_MINUTES);
	if (d < 1 || d > l) return g_strdup("the usual match length must be from 1 minute to the longest match.");
	cJSON* r = cJSON_GetObjectItem(v, "troubleRttMs");
	if (r && (!cJSON_IsNumber(r) || r->valuedouble < 1 || r->valuedouble > 60000)) return g_strdup("the round trip limit must be 1 to 60000 ms.");
	cJSON* lp = cJSON_GetObjectItem(v, "troubleLossPct");
	if (lp && (!cJSON_IsNumber(lp) || lp->valuedouble < 0 || lp->valuedouble > 100)) return g_strdup("the loss limit must be 0 to 100 %.");
	for (cJSON* f = v->child; f; ) {
		cJSON* next = f->next;
		gboolean known = FALSE;
		for (int i = 0; SETUP_KEYS[i]; i++) if (f->string && !strcmp(f->string, SETUP_KEYS[i])) known = TRUE;
		if (!known) {
			if (notes) kit_configio_note(notes, "The setting '%.32s' is not used and was left out.", f->string ? f->string : "?");
			cJSON_Delete(cJSON_DetachItemViaPointer(v, f));
		}
		f = next;
	}
	return NULL;
}

static int Setup_Apply(cJSON* v) {
	cJSON* settings = ACAP_Get_Config("settings");
	if (!settings) return 0;
	for (cJSON* f = v->child; f; f = f->next) {
		if (cJSON_GetObjectItem(settings, f->string)) cJSON_ReplaceItemInObject(settings, f->string, cJSON_Duplicate(f, 1));
		else cJSON_AddItemToObject(settings, f->string, cJSON_Duplicate(f, 1));
		Settings_Updated(f->string, cJSON_GetObjectItem(settings, f->string));
	}
	return ACAP_FILE_Write("localdata/settings.json", settings);
}

static cJSON* Setup_Get(void) {
	cJSON* settings = ACAP_Get_Config("settings");
	cJSON* o = cJSON_CreateObject();
	for (int i = 0; SETUP_KEYS[i]; i++) {
		cJSON* v = cJSON_GetObjectItem(settings, SETUP_KEYS[i]);
		if (v) cJSON_AddItemToObject(o, SETUP_KEYS[i], cJSON_Duplicate(v, 1));
	}
	return o;
}

static void HTTP_setup(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	if (is_get(request)) { cJSON* o = Setup_Get(); ACAP_HTTP_Respond_JSON(response, o); cJSON_Delete(o); return; }
	cJSON* in = json_post(response, request);
	if (!in) return;
	gchar* why = Setup_Check(in, NULL);
	if (why) ACAP_HTTP_Respond_Error(response, 400, why);
	else if (!Setup_Apply(in)) ACAP_HTTP_Respond_Error(response, 500, "The settings could not be saved");
	else { kit_log("Settings", "Saved", "", who_of(request)); respond_ok(response, "Saved"); }
	g_free(why);
	cJSON_Delete(in);
}

/*---------------------------------------------------------------- results and metrics */
static void HTTP_results(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	if (is_get(request)) {
		cJSON* o = cJSON_CreateObject();
		cJSON_AddItemToObject(o, "results", pt_results_json());
		ACAP_HTTP_Respond_JSON(response, o);
		cJSON_Delete(o);
		return;
	}
	cJSON* in = json_post(response, request);
	if (!in) return;
	if (str(in, "action") && !strcmp(str(in, "action"), "clear")) { pt_results_clear(who_of(request)); respond_ok(response, "Cleared"); }
	else ACAP_HTTP_Respond_Error(response, 400, "action must be clear");
	cJSON_Delete(in);
}

static void HTTP_metrics(const ACAP_HTTP_Response response, const ACAP_HTTP_Request request) {
	char* f = ACAP_HTTP_Request_Param(request, "format");
	if (f && !strcmp(f, "prom")) {
		gchar* text = pt_metrics_prom();
		ACAP_HTTP_Header_TEXT(response);
		ACAP_HTTP_Respond_Data(response, strlen(text), text);
		g_free(text);
	} else {
		cJSON* o = pt_metrics_json();
		ACAP_HTTP_Respond_JSON(response, o);
		cJSON_Delete(o);
	}
	free(f);
}

/*---------------------------------------------------------------- configio: copy to other cameras */
static cJSON* Cameras_Get(void) { return pt_cameras_json(FALSE); }
static gchar* Cameras_Check(cJSON* v, cJSON* notes) { return pt_cameras_check(v, notes); }
static int Cameras_Apply(cJSON* v) { return pt_cameras_apply(v); }
static const char* const camStrip[] = { "id", NULL };
static const KitConfigSection camSection = { "cameras", "Other cameras", 1, NULL, camStrip, Cameras_Get, Cameras_Check, Cameras_Apply };
static const KitConfigSection setSection = { "settings", "Settings", 0, NULL, NULL, Setup_Get, Setup_Check, Setup_Apply };

static gboolean signal_handler(gpointer user_data) {
	(void)user_data;
	if (main_loop && g_main_loop_is_running(main_loop)) g_main_loop_quit(main_loop);
	return G_SOURCE_REMOVE;
}

int main(void) {
	/* Lower priority first, before any thread starts: video and the camera come first */
	int lowered = setpriority(PRIO_PROCESS, 0, 10) == 0;
	signal(SIGPIPE, SIG_IGN);
	openlog(APP_PACKAGE, LOG_PID | LOG_CONS, LOG_USER);
	LOG("------ Starting %s ------\n", APP_NAME);
	if (!lowered) LOG("Could not lower the priority\n");
	g_mutex_init(&setLock);
	pt_networks_set("10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16");

	main_loop = g_main_loop_new(NULL, FALSE);
	ACAP_Init(APP_PACKAGE, Settings_Updated);
	kit_init(APP_PACKAGE, APP_NAME);
	kit_limits(MEM_LIMIT_KB);
	pt_events_init();
	pt_check_init();
	pt_match_init();
	pt_peers_init();

	ACAP_HTTP_Node("match", HTTP_match);
	ACAP_HTTP_Node("start", HTTP_start);
	ACAP_HTTP_Node("check", HTTP_check);
	ACAP_HTTP_Node("cameras", HTTP_cameras);
	ACAP_HTTP_Node("test", HTTP_test);
	ACAP_HTTP_Node("setup", HTTP_setup);
	ACAP_HTTP_Node("results", HTTP_results);
	ACAP_HTTP_Node("metrics", HTTP_metrics);
	kit_configio_section(&camSection);
	kit_configio_section(&setSection);
	kit_log(APP_NAME, "Started", "", NULL);

	GSource* sig = g_unix_signal_source_new(SIGTERM);
	if (sig) { g_source_set_callback(sig, signal_handler, NULL, NULL); g_source_attach(sig, NULL); }
	g_main_loop_run(main_loop);
	pt_match_stop(APP_NAME " stopping", TRUE);
	kit_log_flush();
	LOG("Stopping %s\n", APP_NAME);
	closelog();
	return 0;
}
